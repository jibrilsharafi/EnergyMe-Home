// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "channel_groups.h"

#include <cstring>

namespace ChannelGroups {

static bool conflicts(const Member &a, const Member &b) {
    return a.active && b.active && a.role != b.role && std::strcmp(a.groupLabel, b.groupLabel) == 0;
}

static bool same(const Member &a, const Member &b) {
    return a.active == b.active && a.role == b.role && std::strcmp(a.groupLabel, b.groupLabel) == 0;
}

uint32_t settle(const Member *live, const Member *wanted, size_t count, uint32_t mask) {
    uint32_t refused;
    do { // each round but the last clears at least one bit of mask
        refused = 0;
        for (size_t self = 0; self < count; self++) {
            if (!(mask & (1UL << self)) || same(live[self], wanted[self])) continue;
            for (size_t i = 0; i < count; i++) {
                const Member &other = (mask & (1UL << i)) ? wanted[i] : live[i];
                if (i != self && conflicts(wanted[self], other)) refused |= 1UL << self;
            }
        }
        mask &= ~refused;
    } while (refused);
    return mask;
}

}  // namespace ChannelGroups
