#pragma once

#include <cstdint>

namespace RDNA4 {

// BAR5 must expose at least one aligned 32-bit register.
constexpr bool validRegisterAperture(std::uint64_t length) noexcept {
	return length >= sizeof(std::uint32_t) &&
	       (length & (sizeof(std::uint32_t) - 1)) == 0;
}

// Check the end of a 32-bit MMIO read without an overflow-prone offset + 4.
constexpr bool validRegisterRead32(std::uint64_t length, std::uint32_t byteOffset) noexcept {
	return validRegisterAperture(length) &&
	       (byteOffset & (sizeof(std::uint32_t) - 1)) == 0 &&
	       static_cast<std::uint64_t>(byteOffset) <= length - sizeof(std::uint32_t);
}

} // namespace RDNA4
