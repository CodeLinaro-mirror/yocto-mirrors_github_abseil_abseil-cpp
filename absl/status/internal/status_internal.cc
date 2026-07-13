// Copyright 2023 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/status/internal/status_internal.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/macros.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/debugging/leak_check.h"
#include "absl/debugging/stacktrace.h"
#include "absl/debugging/symbolize.h"
#include "absl/functional/function_ref.h"
#include "absl/hash/hash.h"
#include "absl/status/status.h"
#include "absl/status/status_payload_printer.h"
#include "absl/strings/cord.h"
#include "absl/strings/escaping.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/optional_ref.h"
#include "absl/types/source_location.h"
#include "absl/types/span.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace status_internal {

void StatusRep::Unref() const {
  // Fast path: if ref==1, there is no need for a RefCountDec (since
  // this is the only reference and therefore no other thread is
  // allowed to be mucking with r).
  if (ref_.load(std::memory_order_acquire) == 1 ||
      ref_.fetch_sub(1, std::memory_order_acq_rel) - 1 == 0) {
    delete this;
  }
}

constexpr size_t kPayloadIndexThreshold = 8;

struct Payloads::Index {
  struct Slot {
    mutable size_t index;
  };

  struct Hash {
    using is_transparent = void;
    const std::vector<Payload>* absl_nonnull payloads;

    size_t operator()(Slot slot) const {
      return absl::HashOf(absl::string_view((*payloads)[slot.index].type_url));
    }
    size_t operator()(absl::string_view type_url) const {
      return absl::HashOf(type_url);
    }
  };

  struct Eq {
    using is_transparent = void;
    const std::vector<Payload>* absl_nonnull payloads;

    bool operator()(Slot a, Slot b) const {
      return a.index == b.index ||
             (*payloads)[a.index].type_url == (*payloads)[b.index].type_url;
    }
    bool operator()(Slot a, absl::string_view b) const {
      return (*payloads)[a.index].type_url == b;
    }
    bool operator()(absl::string_view a, Slot b) const {
      return a == (*payloads)[b.index].type_url;
    }
  };

  // Opt out of Hashtablez sampling so Status payload indexes do not pollute
  // profiles or invoke stack-trace capture inside SetPayload.
  template <typename T>
  struct UnprofiledAllocator : std::allocator<T> {
    UnprofiledAllocator() = default;
    template <typename U>
    UnprofiledAllocator(const UnprofiledAllocator<U>&) noexcept {}
    template <typename U>
    struct rebind {
      using other = UnprofiledAllocator<U>;
    };
  };

  explicit Index(const std::vector<Payload>* absl_nonnull payloads)
      : by_url(0, Hash{payloads}, Eq{payloads}) {}
  ABSL_ATTRIBUTE_NOINLINE ~Index() = default;

  ABSL_ATTRIBUTE_NOINLINE const Payload* absl_nullable Find(
      const std::vector<Payload>& payloads, absl::string_view type_url) const {
    auto it = by_url.find(type_url);
    return it != by_url.end() ? &payloads[it->index] : nullptr;
  }

  ABSL_ATTRIBUTE_NOINLINE void Set(std::vector<Payload>& payloads,
                                   absl::string_view type_url,
                                   absl::Cord payload) {
    if (auto it = by_url.find(type_url); it != by_url.end()) {
      payloads[it->index].payload = std::move(payload);
      return;
    }
    const size_t new_index = payloads.size();
    payloads.emplace_back(std::string(type_url), std::move(payload));
    ABSL_INTERNAL_TRY {
      by_url.insert(Slot{new_index});
    }
    ABSL_INTERNAL_CATCH_ANY {
      payloads.pop_back();
      ABSL_INTERNAL_RETHROW;
    }
  }

  ABSL_ATTRIBUTE_NOINLINE bool Erase(std::vector<Payload>& payloads,
                                     absl::string_view type_url) {
    auto it = by_url.find(type_url);
    if (it == by_url.end()) return false;
    const size_t idx = it->index;
    by_url.erase(it);
    const size_t last = payloads.size() - 1;
    if (idx != last) {
      auto last_it = by_url.find(Slot{last});
      payloads[idx] = std::move(payloads[last]);
      last_it->index = idx;
    }
    payloads.pop_back();
    return true;
  }

  absl::flat_hash_set<Slot, Hash, Eq, UnprofiledAllocator<Slot>> by_url;
};

static_assert(sizeof(Payloads) <= sizeof(absl::InlinedVector<Payload, 1>),
              "Payloads should fit in the same size class as "
              "InlinedVector<Payload, 1>");

Payloads::Multi::Multi(std::vector<Payload> payloads_arg,
                       std::unique_ptr<Index> index_arg) noexcept
    : payloads(std::move(payloads_arg)), index(std::move(index_arg)) {}
Payloads::Multi::~Multi() = default;

Payloads::Storage Payloads::CopyStorage(const Storage& other) {
  if (const auto* single = std::get_if<Payload>(&other)) {
    return Storage(std::in_place_type<Payload>, *single);
  }
  const auto* multi = std::get_if<Multi>(&other);
  assert(multi != nullptr);
  if (multi->payloads.size() == 1) {
    return Storage(std::in_place_type<Payload>, multi->payloads[0]);
  }
  return Storage(std::in_place_type<Multi>, multi->payloads, nullptr);
}

Payloads::Payloads(absl::string_view type_url, absl::Cord payload)
    : storage_(std::in_place_type<Payload>, std::string(type_url),
               std::move(payload)) {}

Payloads::Payloads(const Payloads& other)
    : storage_(CopyStorage(other.storage_)) {
  if (auto* multi = std::get_if<Multi>(&storage_)) {
    if (ABSL_PREDICT_FALSE(multi->payloads.size() > kPayloadIndexThreshold)) {
      BuildIndex(*multi);
    }
  }
}

Payloads::~Payloads() = default;

void Payloads::BuildIndex(Multi& multi) {
  auto index = std::make_unique<Index>(&multi.payloads);
  index->by_url.reserve(multi.payloads.size());
  for (size_t i = 0; i < multi.payloads.size(); ++i) {
    index->by_url.insert(Index::Slot{i});
  }
  multi.index = std::move(index);
}

const Payload* absl_nullable Payloads::Find(absl::string_view type_url) const {
  absl::Span<const Payload> payloads;
  if (const auto* multi = std::get_if<Multi>(&storage_)) {
    if (ABSL_PREDICT_FALSE(multi->index != nullptr)) {
      return multi->index->Find(multi->payloads, type_url);
    }
    payloads = multi->payloads;
  } else {
    payloads = absl::MakeConstSpan(std::get_if<Payload>(&storage_), 1);
  }
  for (const Payload& payload : payloads) {
    if (payload.type_url == type_url) return &payload;
  }
  return nullptr;
}

void Payloads::TransitionToMulti(absl::string_view type_url,
                                 absl::Cord payload) {
  auto* single = std::get_if<Payload>(&storage_);
  assert(single != nullptr);
  std::vector<Payload> payloads;
  payloads.reserve(2);
  Payload new_payload(std::string(type_url), std::move(payload));
  payloads.push_back(std::move(*single));
  payloads.push_back(std::move(new_payload));
  storage_.emplace<Multi>(std::move(payloads), nullptr);
}

void Payloads::Set(std::unique_ptr<Payloads>& self, absl::string_view type_url,
                   absl::Cord payload) {
  if (self == nullptr) {
    self = std::make_unique<Payloads>(type_url, std::move(payload));
    return;
  }
  if (auto* single = std::get_if<Payload>(&self->storage_)) {
    if (single->type_url == type_url) {
      single->payload = std::move(payload);
      return;
    }
    self->TransitionToMulti(type_url, std::move(payload));
    return;
  }
  auto* multi = std::get_if<Multi>(&self->storage_);
  assert(multi != nullptr);
  if (ABSL_PREDICT_FALSE(multi->index != nullptr)) {
    multi->index->Set(multi->payloads, type_url, std::move(payload));
    return;
  }
  for (Payload& existing : multi->payloads) {
    if (existing.type_url == type_url) {
      existing.payload = std::move(payload);
      return;
    }
  }
  multi->payloads.emplace_back(std::string(type_url), std::move(payload));
  if (ABSL_PREDICT_FALSE(multi->payloads.size() > kPayloadIndexThreshold)) {
    BuildIndex(*multi);
  }
}

bool Payloads::Erase(std::unique_ptr<Payloads>& self,
                     absl::string_view type_url) {
  if (auto* single = std::get_if<Payload>(&self->storage_)) {
    if (single->type_url != type_url) return false;
    self.reset();
    return true;
  }
  auto* multi = std::get_if<Multi>(&self->storage_);
  assert(multi != nullptr);
  if (ABSL_PREDICT_FALSE(multi->index != nullptr)) {
    if (!multi->index->Erase(multi->payloads, type_url)) return false;
    if (multi->payloads.empty()) self.reset();
    return true;
  }
  auto& payloads = multi->payloads;
  for (auto it = payloads.begin(); it != payloads.end(); ++it) {
    if (it->type_url == type_url) {
      payloads.erase(it);
      if (payloads.empty()) self.reset();
      return true;
    }
  }
  return false;
}

std::optional<absl::Cord> StatusRep::GetPayload(
    absl::string_view type_url) const {
  if (payloads_ == nullptr) return std::nullopt;
  if (const Payload* payload = payloads_->Find(type_url)) {
    return payload->payload;
  }
  return std::nullopt;
}

void StatusRep::SetPayload(absl::string_view type_url, absl::Cord payload) {
  Payloads::Set(payloads_, type_url, std::move(payload));
}

StatusRep::EraseResult StatusRep::ErasePayload(absl::string_view type_url) {
  if (payloads_ == nullptr || !Payloads::Erase(payloads_, type_url)) {
    return {false, Status::PointerToRep(this)};
  }
  if (payloads_ == nullptr && message_.empty() &&
      code_ != absl::StatusCode::kOk) {
    // Special case: If this can be represented inlined, it MUST be inlined
    // (== depends on this behavior). An out-of-line StatusRep with
    // StatusCode::kOk originates from Status::MakeNonOkStatusWithOkCode and
    // must stay out-of-line so it does not become OkStatus().
    EraseResult result = {true, Status::CodeToInlinedRep(code_)};
    Unref();
    return result;
  }
  return {true, Status::PointerToRep(this)};
}

void StatusRep::ForEachPayload(
    absl::FunctionRef<void(absl::string_view, const absl::Cord&)> visitor)
    const {
  if (auto* payloads = payloads_.get()) {
    absl::Span<const Payload> span = payloads->span();
    bool in_reverse =
        span.size() > 1 && reinterpret_cast<uintptr_t>(payloads) % 13 > 6;

    for (size_t index = 0; index < span.size(); ++index) {
      const auto& elem = span[in_reverse ? span.size() - 1 - index : index];

#ifdef NDEBUG
      visitor(elem.type_url, elem.payload);
#else
      // In debug mode invalidate the type url to prevent users from relying on
      // this string lifetime.

      // NOLINTNEXTLINE intentional extra conversion to force temporary.
      visitor(std::string(elem.type_url), elem.payload);
#endif  // NDEBUG
    }
  }
}

absl::Span<const SourceLocation> StatusRep::GetSourceLocations() const {
  return absl::MakeSpan(source_locations_);
}

void StatusRep::AddSourceLocation(absl::SourceLocation loc) {
  source_locations_.push_back(loc);
}

std::string StatusRep::ToString(StatusToStringMode mode) const {
  std::string text;
  absl::StrAppend(&text, absl::StatusCodeToString(code()), ": ", message());

  const bool with_payload = (mode & StatusToStringMode::kWithPayload) ==
                            StatusToStringMode::kWithPayload;

  if (with_payload) {
    status_internal::StatusPayloadPrinter printer =
        status_internal::GetStatusPayloadPrinter();
    this->ForEachPayload([&](absl::string_view type_url,
                             const absl::Cord& payload) {
      std::optional<std::string> result;
      if (printer) result = printer(type_url, payload);
      absl::StrAppend(
          &text, " [", type_url, "='",
          result.has_value() ? *result : absl::CHexEscape(std::string(payload)),
          "']");
    });
  }
  const bool with_source_location =
      (mode & StatusToStringMode::kWithSourceLocation) ==
      StatusToStringMode::kWithSourceLocation;
  if (with_source_location && !source_locations_.empty()) {
    absl::string_view whitespace = (absl::Hash<int>{}(42) % 2 == 0) ? "" : " ";
    absl::StrAppend(&text, "\n=== Source Location Trace: ===", whitespace,
                    "\n");
    for (const absl::SourceLocation loc : GetSourceLocations()) {
      absl::StrAppend(&text, loc.file_name(), ":", loc.line(), "\n");
    }
  }

  return text;
}

template <typename FindFn>
static bool PayloadsEqualWithFind(absl::Span<const Payload> larger,
                                  [[maybe_unused]] bool has_extra_payload,
                                  FindFn find_in_smaller) {
  for (const auto& payload : larger) {

    const Payload* other_payload = find_in_smaller(payload.type_url);
    if (other_payload == nullptr) return false;
    if (payload.payload != other_payload->payload) {
      return false;
    }
  }
  return true;
}

ABSL_ATTRIBUTE_NOINLINE static bool PayloadsEqualIndexed(
    absl::Span<const Payload> larger, bool has_extra_payload,
    const Payloads& smaller) {
  return PayloadsEqualWithFind(
      larger, has_extra_payload,
      [&](absl::string_view url) { return smaller.Find(url); });
}

ABSL_ATTRIBUTE_NOINLINE static bool PayloadsEqual(const Payloads& lhs,
                                                  const Payloads& rhs) {
  absl::Span<const Payload> larger = lhs.span();
  absl::Span<const Payload> smaller_span = rhs.span();
  const Payloads* smaller = &rhs;
  if (larger.size() < smaller_span.size()) {
    std::swap(larger, smaller_span);
    smaller = &lhs;
  }
  if (larger.size() != smaller_span.size()) return false;
  const bool has_extra_payload = larger.size() > smaller_span.size();
  if (ABSL_PREDICT_FALSE(smaller->HasIndex())) {
    return PayloadsEqualIndexed(larger, has_extra_payload, *smaller);
  }
  return PayloadsEqualWithFind(
      larger, has_extra_payload, [&](absl::string_view url) {
        for (const Payload& candidate : smaller_span) {
          if (candidate.type_url == url) return &candidate;
        }
        return static_cast<const Payload*>(nullptr);
      });
}

bool StatusRep::operator==(const StatusRep& other) const {
  assert(this != &other);
  if (code_ != other.code_) return false;
  if (message_ != other.message_) return false;
  const status_internal::Payloads* this_payloads = payloads_.get();
  const status_internal::Payloads* other_payloads = other.payloads_.get();
  if (this_payloads == nullptr && other_payloads == nullptr) return true;
  if (this_payloads == nullptr || other_payloads == nullptr) {
    return false;
  }
  return PayloadsEqual(*this_payloads, *other_payloads);
}

StatusRep* absl_nonnull StatusRep::Clone(
    absl::optional_ref<absl::string_view> new_message, bool include_payloads,
    bool include_source_locations) const {
  // Optimization: no need to create a clone if we already have a refcount of 1.
  if (ref_.load(std::memory_order_acquire) == 1 && !new_message.has_value() &&
      include_payloads && include_source_locations) {
    // All StatusRep instances are heap allocated and mutable, therefore this
    // const_cast will never cast away const from a stack instance.
    //
    // CloneAndUnref is the only method that doesn't involve an external cast to
    // get a mutable StatusRep* from the uintptr_t rep stored in Status.
    return const_cast<StatusRep*>(this);
  }
  std::unique_ptr<status_internal::Payloads> payloads;
  if (include_payloads && payloads_) {
    payloads = std::make_unique<status_internal::Payloads>(*payloads_);
  }
  auto* new_rep = new StatusRep(code_, new_message.value_or(message_),
                                std::move(payloads));
  if (include_source_locations) {
    new_rep->source_locations_ = source_locations_;
  }
  return new_rep;
}

StatusRep* absl_nonnull StatusRep::CloneAndUnref() const {
  return CloneAndUnref(std::nullopt, true, true);
}

StatusRep* absl_nonnull StatusRep::CloneAndUnref(
    absl::optional_ref<absl::string_view> new_message, bool include_payloads,
    bool include_source_locations) const {
  StatusRep* new_rep =
      Clone(new_message, /*include_payloads=*/include_payloads,
            /*include_source_locations=*/include_source_locations);
  if (new_rep != this) {
    Unref();
  }
  return new_rep;
}

// Convert canonical code to a value known to this binary.
absl::StatusCode MapToLocalCode(int value) {
  absl::StatusCode code = static_cast<absl::StatusCode>(value);
  switch (code) {
    case absl::StatusCode::kOk:
    case absl::StatusCode::kCancelled:
    case absl::StatusCode::kUnknown:
    case absl::StatusCode::kInvalidArgument:
    case absl::StatusCode::kDeadlineExceeded:
    case absl::StatusCode::kNotFound:
    case absl::StatusCode::kAlreadyExists:
    case absl::StatusCode::kPermissionDenied:
    case absl::StatusCode::kResourceExhausted:
    case absl::StatusCode::kFailedPrecondition:
    case absl::StatusCode::kAborted:
    case absl::StatusCode::kOutOfRange:
    case absl::StatusCode::kUnimplemented:
    case absl::StatusCode::kInternal:
    case absl::StatusCode::kUnavailable:
    case absl::StatusCode::kDataLoss:
    case absl::StatusCode::kUnauthenticated:
      return code;
    default:
      return absl::StatusCode::kUnknown;
  }
}

const char* absl_nonnull MakeCheckFailString(
    const absl::Status* absl_nonnull status, const char* absl_nonnull prefix) {
  // There's no need to free this string since the process is crashing.
  return absl::IgnoreLeak(
             new std::string(absl::StrCat(
                 prefix, " (",
                 status->ToString(StatusToStringMode::kWithEverything), ")")))
      ->c_str();
}

}  // namespace status_internal

ABSL_NAMESPACE_END
}  // namespace absl
