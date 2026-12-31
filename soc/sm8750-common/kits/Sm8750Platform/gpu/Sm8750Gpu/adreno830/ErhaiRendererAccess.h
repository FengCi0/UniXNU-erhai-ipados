// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>

// Application rendering and ownership of the physical display are distinct.
// The service declaration only concerns the board's accelerator.
namespace ErhaiRendererAccess {
constexpr char process[] = "backboardd";
constexpr char identity[] = "com.apple.backboardd";
constexpr char serviceKey[] = "NativeSandboxGrantProcess";
constexpr uint32_t gpu = 0x4147, handoff = 0x4148;
enum class Decision { Standard, Renderer, Deny };

inline Decision decide(const char *name, bool platform, const char *identifier,
                       bool ownsTask, uint32_t type) {
    if (!ownsTask || !name || !*name || !identifier || !*identifier) return Decision::Deny;
    if (!strcmp(name, process)) {
        if (!platform || strcmp(identifier, identity)) return Decision::Deny;
        return type == gpu || type == handoff ? Decision::Renderer : Decision::Deny;
    }
    // Signed applications and system extensions only get their own GPU client.
    return type == gpu ? Decision::Standard : Decision::Deny;
}
}
