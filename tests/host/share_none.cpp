// SPDX-License-Identifier: GPL-3.0-or-later

// For the host tests that link kernel/kevent.cpp without kernel/path.cpp: no shared folder.
#include "../../kernel/path.h"

namespace idroid::path {
const char* share_guest() { return ""; }
}  // namespace idroid::path
