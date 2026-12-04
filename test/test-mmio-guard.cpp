#include "mmio_guard.hpp"

#include <cassert>
#include <cstdint>
#include <limits>

using RDNA4::validRegisterAperture;
using RDNA4::validRegisterRead32;
using RDNA4::validRegisterDword32;

static_assert(!validRegisterAperture(0));
static_assert(!validRegisterAperture(1));
static_assert(!validRegisterAperture(2));
static_assert(!validRegisterAperture(3));
static_assert(validRegisterAperture(4));
static_assert(validRegisterAperture(0x1000));
static_assert(validRegisterDword32(4, 0));
static_assert(validRegisterDword32(8, 1));
static_assert(!validRegisterDword32(8, 2));
static_assert(!validRegisterDword32(3, 0));
static_assert(!validRegisterDword32(0x100000000ULL, UINT32_MAX));
static_assert(!validRegisterAperture(5));

static_assert(validRegisterRead32(4, 0));
static_assert(validRegisterRead32(8, 4));
static_assert(validRegisterRead32(0x1000, 0x0FFC));
static_assert(!validRegisterRead32(0, 0));
static_assert(!validRegisterRead32(3, 0));
static_assert(!validRegisterRead32(4, 4));
static_assert(!validRegisterRead32(8, 1));
static_assert(!validRegisterRead32(8, 2));
static_assert(!validRegisterRead32(8, 3));
static_assert(!validRegisterRead32(0x1000, UINT32_MAX));
static_assert(!validRegisterRead32(0x1000, UINT32_MAX - 3));
static_assert(validRegisterRead32(0x100000000ULL, UINT32_MAX - 3));

int main() {
	assert(validRegisterRead32(4096, 4092));
	assert(validRegisterDword32(4096, 1023));
	assert(!validRegisterDword32(4096, 1024));
	assert(!validRegisterRead32(4096, 4096));
	assert(!validRegisterRead32(4096, std::numeric_limits<std::uint32_t>::max() - 3));
	return 0;
}
