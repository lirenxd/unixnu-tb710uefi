/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * cc -std=c11 -Wall -Werror Scripts/test_boot_status.c -o test-boot-status */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#define STATIC static
#define VOID void
#define CONST const
#define IN
#define OUT
#define BOOLEAN int
#define UINTN size_t
#define UINT64 uint64_t
#define UINT8 uint8_t
#include "../Platform/Lenovo/tb710fuPkg/Include/Tb710fuBootStatus.h"

int main(void) {
  TB710FU_BOOT_STATUS missing = {0};
  assert(!Tb710fuHoldForAndroid(&missing));
  for (unsigned flags = 0; flags < 256; ++flags) {
    TB710FU_BOOT_STATUS a = {0};
    /* Changing unrelated GPT bits must not change the result. */
    Tb710fuObserveBoot(&a, ((uint64_t)flags << 48) | UINT64_C(0xff00ffffffffffff));
    assert(a.Matches == 1);
    assert(a.Active == !!(flags & 4));
    assert(a.Tries == ((flags >> 3) & 7));
    assert(a.Successful == !!(flags & 64));
    assert(a.Unbootable == !!(flags & 128));
    assert(Tb710fuHoldForAndroid(&a) ==
           ((flags & 4) && ((flags & 128) || !(flags & 64))));
    Tb710fuObserveBoot(&a, UINT64_C(0x3f) << 48);
    assert(a.Matches == 2 && !Tb710fuHoldForAndroid(&a));
  }
  puts("boot status: all 256 flag bytes, duplicate and absent entries passed");
  return 0;
}
