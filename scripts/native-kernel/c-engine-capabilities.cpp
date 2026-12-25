/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cpu/arm64/id_registers.hpp"
#include <cstdio>
int main() {
 using namespace uml::cpu::arm64::detail;
 const auto words=guest_hwcaps(uml::cpu::baseline_host_capabilities());
 const auto isar2=emulated_id_register_value(0xd5380640);
 std::printf("C HWCAP=%lx HWCAP2=%lx ISAR2=%llx ISAR0=%llx\n",words[0],words[1],(unsigned long long)isar2,(unsigned long long)emulated_id_register_value(0xd5380600));
 return words[0]!=0x8c7 || words[1]!=0 || isar2!=0 ||
   emulated_id_register_value(0xd5380600)!=0x11000 ||
   !emulated_id_register(0xd5380000) || !emulated_id_register(0xd53804a0) ||
   emulated_id_register_value(0xd5380000)!=emulated_midr_el1 ||
   emulated_id_register_value(0xd53800a0)!=emulated_mpidr_el1;
}
