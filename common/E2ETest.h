#pragma once

#include "E2E.h"

// For E2ESelftest.cpp only: product code seals through EpochSealer / RecordSealer.
// A seal is allowed exactly once per key and counter.
namespace e2e {

// Stateless: counter = h.seq, kind = h.kind, header = recordHeader(h).
// seq UINT64_MAX is refused.
std::optional<Bytes> sealEpochRecord(const Secret32& dataKey, const RecordHeader& h, const Bytes& pt);
// counter UINT64_MAX is refused. nullopt on failure.
std::optional<Bytes> recordSeal(const Secret32& key, Kind kind, uint64_t counter,
                                const Bytes& header, const Bytes& pt);

} // namespace e2e
