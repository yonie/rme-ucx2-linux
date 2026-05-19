/*
 * ff-usb.h — shared libusb scaffolding for the RME Fireface UCX II
 * driver project. Every binary under tools/ links against this.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef FF_USB_H
#define FF_USB_H

#include <libusb-1.0/libusb.h>
#include <stdint.h>

/* The only device this project targets, for now. */
#define RME_VID   0x2a39
#define UCX2_PID  0x3f82

struct ff_dev {
	libusb_context       *ctx;
	libusb_device_handle *handle;
	libusb_device        *dev;
	uint8_t  bus;
	uint8_t  port;
	uint16_t bcd_device;
	char manufacturer[64];
	char product[128];
	char serial[64];
};

/* Open the first matching UCX II. Returns 0 on success, libusb error on failure.
 * Detaches kernel drivers as needed from all vendor-specific interfaces.
 * On success, the caller must call ff_close() to release resources. */
int  ff_open(struct ff_dev *d);
void ff_close(struct ff_dev *d);

/* Map a libusb return code to a printable name. Wraps libusb_strerror with a
 * fallback for unknown codes. */
const char *ff_err(int code);

#endif /* FF_USB_H */
