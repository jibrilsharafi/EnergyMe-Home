// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

#include "channel_types.h"

// The group rule: active channels with exactly the same group label have the same role.
// Inactive channels never measure and carry leftover labels, so the rule skips them.
namespace ChannelGroups {

struct Member {
    bool active;
    ChannelRole role;
    const char *groupLabel;
};

// Which channels of `mask` (bit = index, up to 32) can be written, given the configuration
// before (`live`) and the one the whole write asks for (`wanted`).
//
// A channel that breaks the rule in `wanted` stays as it is in `live`, which can break the
// rule for the ones that were to change with it, so this repeats until the rest holds: a
// group changes role whole or not at all, and unrelated channels are still written.
//
// A channel whose membership and role stay the same is never refused: the one that changes
// against it is, and other edits still apply in a group that already breaks the rule.
uint32_t settle(const Member *live, const Member *wanted, size_t count, uint32_t mask);

}  // namespace ChannelGroups
