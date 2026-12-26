// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include "../include/PianoDspMemory.h"

namespace pianofp {

// The persistent QTEE invoke buffer is also several MiB. Size alone must
// never qualify it for the TA cache or the transient firmware mapping.
enum class Usage { Shared, TaImage, Payload };

constexpr bool largeTaImage(Usage usage, uint32_t bytes) {
    return usage == Usage::TaImage && bytes >= 1024u * 1024u;
}

constexpr bool canBorrowCdsp(Usage usage, uint32_t bytes, uint32_t cdspMode, bool busy) {
    return !cdspMode && !busy && largeTaImage(usage, bytes) && bytes <= PIANO_CDSP_FW_BYTES;
}

} // namespace pianofp
