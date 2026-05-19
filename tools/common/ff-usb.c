/*
 * ff-usb.c — shared libusb scaffolding.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "ff-usb.h"

#include <stdio.h>
#include <string.h>

static int read_string(libusb_device_handle *h, uint8_t idx,
                       char *out, size_t out_sz)
{
	if (idx == 0 || out_sz == 0) {
		if (out_sz)
			out[0] = '\0';
		return 0;
	}
	int n = libusb_get_string_descriptor_ascii(h, idx,
	                                           (unsigned char *)out,
	                                           (int)out_sz);
	if (n < 0) {
		out[0] = '\0';
		return n;
	}
	if ((size_t)n >= out_sz)
		n = (int)out_sz - 1;
	out[n] = '\0';
	return 0;
}

int ff_open(struct ff_dev *d)
{
	int rc;
	memset(d, 0, sizeof(*d));

	rc = libusb_init(&d->ctx);
	if (rc != 0) {
		fprintf(stderr, "libusb_init: %s\n", ff_err(rc));
		return rc;
	}

	d->handle = libusb_open_device_with_vid_pid(d->ctx, RME_VID, UCX2_PID);
	if (!d->handle) {
		fprintf(stderr,
		        "no RME UCX II (%04x:%04x) found, or no permission.\n"
		        "  - is the device plugged in?  (lsusb | grep 2a39)\n"
		        "  - did you run scripts/setup.sh to install the udev rule?\n",
		        RME_VID, UCX2_PID);
		libusb_exit(d->ctx);
		d->ctx = NULL;
		return LIBUSB_ERROR_NO_DEVICE;
	}

	d->dev = libusb_get_device(d->handle);
	d->bus = libusb_get_bus_number(d->dev);
	d->port = libusb_get_port_number(d->dev);

	libusb_set_auto_detach_kernel_driver(d->handle, 1);

	struct libusb_device_descriptor desc;
	rc = libusb_get_device_descriptor(d->dev, &desc);
	if (rc != 0) {
		fprintf(stderr, "libusb_get_device_descriptor: %s\n", ff_err(rc));
		ff_close(d);
		return rc;
	}
	d->bcd_device = desc.bcdDevice;

	read_string(d->handle, desc.iManufacturer, d->manufacturer, sizeof d->manufacturer);
	read_string(d->handle, desc.iProduct,      d->product,      sizeof d->product);
	read_string(d->handle, desc.iSerialNumber, d->serial,       sizeof d->serial);

	return 0;
}

void ff_close(struct ff_dev *d)
{
	if (d->handle) {
		libusb_close(d->handle);
		d->handle = NULL;
	}
	if (d->ctx) {
		libusb_exit(d->ctx);
		d->ctx = NULL;
	}
}

const char *ff_err(int code)
{
	const char *s = libusb_strerror(code);
	return s ? s : "unknown libusb error";
}
