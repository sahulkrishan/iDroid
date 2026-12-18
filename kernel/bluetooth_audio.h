// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace idroid::trap { struct Sys; }

namespace idroid::bluetooth::audio {

void init();
void reset_after_fork();
bool call(const char* path, int number, const uint64_t* args, trap::Sys* result);
void closed(int fd);

}  // namespace idroid::bluetooth::audio
