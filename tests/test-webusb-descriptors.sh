#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cc -pthread -x c -o "$tmp/check" - <<'C'
#define PROTOCOL 1
#define main bridge_main
#include "scripts/webusb.c"
#undef main
#include <assert.h>

int main(void) {
  const uint8_t *d = (const uint8_t *)&descriptors;
  assert(d[4] == sizeof descriptors && d[8] == 11 && d[20] == 2);
  assert(!memcmp(d + 24, legacy + 20, 46));
  for (int offset = 24; offset <= 47; offset += 23) {
    assert(d[offset + 2] == 0 && d[offset + 5] == 255);
    assert(d[offset + 6] == 80 && d[offset + 7] == PROTOCOL);
  }
  const uint8_t *compat = d + 70;
  assert(compat[0] == 0 && compat[1] == 35 && compat[7] == 4);
  assert(compat[9] == 1 && compat[11] == 0 && compat[12] == 1);
  assert(!memcmp(compat + 13, "WINUSB\0", 8));
  const uint8_t *prop = compat + compat[1];
  assert(prop[0] == 0 && prop[7] == 5 && prop[9] == 1);
  assert(prop + prop[1] == d + sizeof descriptors);
  assert(prop[11] + 11 == prop[1] && prop[15] == 1);
  assert(prop[19] == 20 && !memcmp(prop + 21, "DeviceInterfaceGUID", 20));
  assert(prop[41] == 39);
  assert(!memcmp(prop + 45, "{62BE45B3-A31F-45E0-A240-4CFF61B6B53D}", 39));
}
C
"$tmp/check"
