/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KOBOX_POWER_EC_IO_H
#define KOBOX_POWER_EC_IO_H
#include <asm/io.h>
unsigned char kobox_power_ec_inb(unsigned short address);
void kobox_power_ec_outb(unsigned char value, unsigned short address);
#undef inb
#undef outb
#define inb(address) kobox_power_ec_inb(address)
#define outb(value, address) kobox_power_ec_outb(value, address)
#undef pr_fmt
#endif
