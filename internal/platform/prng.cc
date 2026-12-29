// Copyright 2020 Google LLC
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

#include "internal/platform/prng.h"

#include <cstdint>
#include <limits>

#include "absl/random/distributions.h"
#include "absl/random/random.h"

namespace nearby {

Prng::Prng() = default;

Prng::~Prng() = default;

int32_t Prng::NextInt32() {
  absl::BitGen bitgen;
  return absl::Uniform<int32_t>(absl::IntervalClosed, bitgen,
                                std::numeric_limits<int32_t>::min(),
                                std::numeric_limits<int32_t>::max());
}

uint32_t Prng::NextUint32() {
  absl::BitGen bitgen;
  return absl::Uniform<uint32_t>(bitgen);
}

int64_t Prng::NextInt64() {
  absl::BitGen bitgen;
  return absl::Uniform<int64_t>(absl::IntervalClosed, bitgen,
                                std::numeric_limits<int64_t>::min(),
                                std::numeric_limits<int64_t>::max());
}

}  // namespace nearby
