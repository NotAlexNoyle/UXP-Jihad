/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef JihadOmxNal_h_
#define JihadOmxNal_h_

#include <stddef.h>
#include <stdint.h>

namespace mozilla {
namespace jihadomx {

// Whether no other picture is decoded from this sample (H.264 with start codes, one access unit): nal_ref_idc is 0 in
// every slice of it. One picture's slices agree (7.4.1), but a sample may hold two fields, the first unreferenced and the
// second not. Such a sample may be left out of the decoder's input with no effect on the rest. Anything not understood:
// false.
inline bool
IsUnreferencedPicture(const uint8_t* aData, size_t aSize)
{
  bool slices = false;
  for (size_t i = 0; i + 3 < aSize; i++) {
    if (aData[i] || aData[i + 1] || aData[i + 2] != 1) {
      continue;
    }
    const uint8_t header = aData[i + 3];
    const uint8_t type = header & 0x1f;
    if (type >= 1 && type <= 5) {
      if (type != 1 || (header & 0x60)) {
        return false;
      }
      slices = true;
    }
    i += 3;
  }
  return slices;
}

} // namespace jihadomx
} // namespace mozilla

#endif // JihadOmxNal_h_
