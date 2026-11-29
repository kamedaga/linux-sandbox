// SPDX-License-Identifier: GPL-2.0-only
#include "power_tables.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <string.h>
#endif

enum { sdt_header = 36, rsdp_size = 36 };

/* x86 table fields are little-endian and the snapshot has no inter-table padding. */
static uint32_t read_length(const unsigned char *sdt)
{
	uint32_t length;
	memcpy(&length, sdt + 4, sizeof(length));
	return length;
}

static unsigned char checksum(const unsigned char *p, size_t n)
{
	unsigned char sum = 0;
	while (n--)
		sum += *p++;
	return -sum;
}

int kobox_power_tables_build(const void *snapshot, size_t bytes, void *image,
			     size_t capacity, uint64_t physical, size_t *required)
{
	const unsigned char *src = snapshot;
	unsigned char *root = image, *xsdt, *tables;
	size_t pos = 0, count = 0, entries, total;
	uint32_t xsdt_size, rsdp_length = rsdp_size;
	uint64_t address;
	int have_ecdt = 0, have_mcfg = 0;

	if (!src || !required)
		return -EINVAL;
	while (pos < bytes) {
		const unsigned char *sdt = src + pos;
		uint32_t n;
		if (bytes - pos < sdt_header)
			return -EINVAL;
		n = read_length(sdt);
		if (n < sdt_header || n > bytes - pos || checksum(sdt, n))
			return -EINVAL;
		if (!count) {
			if (memcmp(sdt, "FACP", 4) || n < 116)
				return -EINVAL;
		} else if (count == 1) {
			if (memcmp(sdt, "DSDT", 4))
				return -EINVAL;
		} else if (!memcmp(sdt, "ECDT", 4)) {
			if (count != 2 || n < 66 || have_ecdt)
				return -EINVAL;
			have_ecdt = 1;
		} else if (!memcmp(sdt, "MCFG", 4)) {
			if (have_mcfg || n < 60 || (n - 44) % 16 || count != 2u + have_ecdt)
				return -EINVAL;
			have_mcfg = 1;
		} else if (memcmp(sdt, "SSDT", 4)) {
			return -EINVAL;
		}
		count++;
		pos += n;
	}
	if (count < 2)
		return -EINVAL;
	entries = count - 1; /* DSDT is reached through FADT. */
	if (entries > (0xffffffffU - sdt_header) / 8)
		return -EOVERFLOW;
	xsdt_size = sdt_header + entries * 8;
	if (__builtin_add_overflow(bytes, (size_t)xsdt_size + rsdp_size, &total))
		return -EOVERFLOW;
	*required = total;
	if (!image)
		return 0;
	if (capacity < total)
		return -ENOSPC;
	if (!physical || physical > (uint64_t)-1 - total)
		return -ERANGE;
	uint32_t fadt_size = read_length(src);
	address = physical + rsdp_size + xsdt_size + fadt_size;
	if (address > 0xffffffffU && fadt_size < 148)
		return -ERANGE;
	xsdt = root + rsdp_size;
	tables = xsdt + xsdt_size;
	memset(root, 0, rsdp_size + (size_t)xsdt_size);
	memcpy(tables, src, bytes);
	/* A FACS is writable shared state (global lock and waking vector).
	 * Its original machine addresses must never alias sandbox RAM. */
	memset(tables + 36, 0, 4);
	if (fadt_size >= 140)
		memset(tables + 132, 0, 8);
	uint32_t legacy = address <= 0xffffffffU ? (uint32_t)address : 0;
	memcpy(tables + 40, &legacy, 4);
	if (fadt_size >= 148)
		memcpy(tables + 140, &address, 8);
	tables[9] = 0;
	tables[9] = checksum(tables, fadt_size);
	memcpy(xsdt, tables, sdt_header);
	memcpy(xsdt, "XSDT", 4);
	memcpy(xsdt + 4, &xsdt_size, 4);
	xsdt[8] = 1;
	xsdt[9] = 0;
	size_t index = 0;
	for (pos = 0; pos < bytes; pos += read_length(tables + pos)) {
		if (pos == fadt_size)
			continue;
		address = physical + rsdp_size + xsdt_size + pos;
		memcpy(xsdt + sdt_header + index++ * 8, &address, 8);
	}
	xsdt[9] = checksum(xsdt, xsdt_size);
	memcpy(root, "RSD PTR ", 8);
	memcpy(root + 9, tables + 10, 6);
	root[15] = 2;
	memcpy(root + 20, &rsdp_length, 4);
	address = physical + rsdp_size;
	memcpy(root + 24, &address, 8);
	root[8] = checksum(root, 20);
	root[32] = checksum(root, rsdp_size);
	return 0;
}
