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
#include <cstdlib>

#include <openssl/rand.h>

namespace nearby {

Prng::Prng() = default;

Prng::~Prng() = default;

std::int32_t Prng::NextInt32() {
  return static_cast<std::int32_t>(NextUint32());
}

std::uint32_t Prng::NextUint32() {
  std::uint32_t value = 0;
  if (RAND_bytes(reinterpret_cast<uint8_t*>(&value), sizeof(value)) != 1) {
    std::abort();
  }
  return value;
}

std::int64_t Prng::NextInt64() {
  std::int64_t value = 0;
  if (RAND_bytes(reinterpret_cast<uint8_t*>(&value), sizeof(value)) != 1) {
    std::abort();
  }
  return value;
}

}  // namespace nearby
