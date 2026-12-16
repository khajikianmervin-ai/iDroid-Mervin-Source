// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of identity::configure_display (built for Android, run on the device): every
// spec the app's PhoneDisplay makes is accepted, stock through the Immersive toggle's
// 22.5:9, and nothing taller.
//   scripts/test-host.sh
#include <cerrno>
#include <cstdio>
#include <initializer_list>

#include "../../kernel/identity.h"
#include "../../kernel/path.h"

// identity::get() looks for the root's identity file through path::resolve: there is no
// root here, so the lookup fails (an errno, as path::resolve answers) and the phone's
// built-in identity stands.
namespace idroid::path {
int resolve(const char*, bool, char*, char*, const char*, bool) { return ENOENT; }
}  // namespace idroid::path

using idroid::identity::configure_display;

static int failures = 0;

static void check(const char* spec, bool want) {
  if (configure_display(spec) != want) {
    printf("FAIL %s: want %s\n", spec, want ? "accepted" : "refused");
    failures++;
  }
}

int main() {
  check("1170x2532@3", true);   // stock
  check("1170x2604@3", true);   // a 20:9 phone
  check("1170x2862@3", true);   // Immersive on a 22:9 Razr 60 Ultra (1224x2992)
  check("780x1908@2", true);    // the same at 2x
  check("1170x2928@3", true);   // Immersive's 22.5:9 limit
  check("1170x2934@3", false);  // past it
  check("1170x2400@3", false);  // shorter than the stock shape
  // Each width at the 22.5:9 limit, rounded to even points as PhoneDisplay rounds it.
  for (unsigned points : {320u, 346u, 390u, 406u, 460u, 520u})
    for (unsigned scale = 2; scale <= 3; scale++) {
      char spec[32];
      snprintf(spec, sizeof spec, "%ux%u@%u", points * scale, 2 * ((points * 5 + 2) / 4) * scale, scale);
      check(spec, true);
    }
  if (failures) return 1;
  puts("identitytest: OK");
  return 0;
}
