#pragma once

namespace RDNA4 {

// Kernel translation units are built with -nostdinc, so keep this header
// independent of the C/C++ standard-library headers.
static_assert(sizeof(unsigned int) == 4, "MMIO register words must be 32-bit");

// BAR5 must expose at least one aligned 32-bit register.
constexpr bool validRegisterAperture(unsigned long long length) noexcept {
	return length >= sizeof(unsigned int) &&
	       (length & (sizeof(unsigned int) - 1)) == 0;
}

// Check the end of a 32-bit MMIO read without an overflow-prone offset + 4.
constexpr bool validRegisterRead32(unsigned long long length, unsigned int byteOffset) noexcept {
	return validRegisterAperture(length) &&
	       (byteOffset & (sizeof(unsigned int) - 1)) == 0 &&
	       static_cast<unsigned long long>(byteOffset) <= length - sizeof(unsigned int);
}

// Validate a register addressed as a dword index without multiplying the index
// by four in its original 32-bit type.
constexpr bool validRegisterDword32(unsigned long long length, unsigned int dwordOffset) noexcept {
	return validRegisterAperture(length) &&
	       static_cast<unsigned long long>(dwordOffset) < length / sizeof(unsigned int);
}

} // namespace RDNA4
