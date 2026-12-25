/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <cstdint>
namespace pinecone::detail {
/* Exactly the retained decoder's HLT, ERET and DAIFSet/DAIFClr control
 * operations, plus WFI. Keep this tied to c-engine-privilege-contracts.cpp:
 * other EL0 system-register policy remains in the register callbacks. */
[[nodiscard]] constexpr bool reject_el0_instruction(std::uint32_t word) noexcept {
    return (word & 0xffe0001fU) == 0xd4400000U ||
           word == 0xd69f03e0U ||
           (word & 0xfffff0dfU) == 0xd50340dfU ||
           word == 0xd503207fU;
}
}
