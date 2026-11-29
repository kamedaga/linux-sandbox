// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <string.h>
#include "power_tables.h"

static void table(unsigned char *p, const char *signature, uint32_t size)
{
	unsigned char sum = 0;
	memcpy(p, signature, 4);
	memcpy(p + 4, &size, 4);
	for (uint32_t i = 0; i < size; ++i)
		sum += p[i];
	p[9] -= sum;
}

static uint64_t addr(const void *p)
{
	uint64_t value;
	memcpy(&value, p, sizeof(value));
	return value;
}

int main(void)
{
	unsigned char snapshot[148+36+66+36+37] = {0}, image[512];
	const uint64_t physical = UINT64_C(0x200000000);
	size_t size = 0;
	unsigned char *xsdt = image + 36, *fadt = xsdt + 36 + 4*8;
	table(snapshot, "FACP", 148);
	table(snapshot+148, "DSDT", 36);
	table(snapshot+184, "ECDT", 66);
	table(snapshot+250, "SSDT", 36);
	table(snapshot+286, "SSDT", 37);
	assert(!kobox_power_tables_build(snapshot, sizeof(snapshot), NULL, 0, 0, &size));
	assert(size == sizeof(snapshot) + 104);
	assert(!kobox_power_tables_build(snapshot, sizeof(snapshot), image, size, physical, &size));
	assert(addr(image+24) == physical+36);
	assert(addr(xsdt+36) == physical+104);
	assert(addr(xsdt+44) == physical+104+184);
	assert(addr(xsdt+52) == physical+104+250);
	assert(addr(xsdt+60) == physical+104+286);
	assert(addr(fadt+140) == physical+104+148);
	assert(!memcmp(fadt+148, snapshot+148, sizeof(snapshot)-148));
	assert(kobox_power_tables_build(snapshot, sizeof(snapshot), image, size-1, physical, &size) == -ENOSPC);
	snapshot[322] ^= 1;
	assert(kobox_power_tables_build(snapshot, sizeof(snapshot), image, sizeof(image), physical, &size) == -EINVAL);
	return 0;
}
