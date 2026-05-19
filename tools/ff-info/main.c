/*
 * ff-info — Stage 0 verification tool.
 *
 * Opens the connected RME Fireface UCX II via libusb, prints its string
 * descriptors and the full active configuration (interfaces, alt settings,
 * endpoints). Used to confirm we have permission to talk to the device
 * before any of the harder stages.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "ff-usb.h"

#include <stdio.h>

static const char *xfer_type(uint8_t bmAttributes)
{
	switch (bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) {
	case LIBUSB_TRANSFER_TYPE_CONTROL:     return "control";
	case LIBUSB_TRANSFER_TYPE_ISOCHRONOUS: return "iso";
	case LIBUSB_TRANSFER_TYPE_BULK:        return "bulk";
	case LIBUSB_TRANSFER_TYPE_INTERRUPT:   return "interrupt";
	default:                               return "?";
	}
}

static const char *iface_class_name(uint8_t cls, uint8_t sub)
{
	if (cls == 0xff) return "vendor-specific";
	if (cls == 0x01 && sub == 0x03) return "USB-MIDI";
	if (cls == 0x01 && sub == 0x01) return "USB-Audio control";
	if (cls == 0x01 && sub == 0x02) return "USB-Audio streaming";
	if (cls == 0x01) return "USB-Audio (other)";
	return "?";
}

static void dump_endpoint(const struct libusb_endpoint_descriptor *ep)
{
	uint8_t addr = ep->bEndpointAddress;
	const char *dir = (addr & LIBUSB_ENDPOINT_IN) ? "IN " : "OUT";
	printf("      EP 0x%02x  %s  %-9s  maxpkt=%-5u bInterval=%u\n",
	       addr, dir, xfer_type(ep->bmAttributes),
	       ep->wMaxPacketSize, ep->bInterval);
}

static void dump_interface(const struct libusb_interface *iface)
{
	for (int a = 0; a < iface->num_altsetting; a++) {
		const struct libusb_interface_descriptor *d = &iface->altsetting[a];
		printf("    IF %u alt %u  class=0x%02x sub=0x%02x  (%s)  endpoints=%u\n",
		       d->bInterfaceNumber, d->bAlternateSetting,
		       d->bInterfaceClass, d->bInterfaceSubClass,
		       iface_class_name(d->bInterfaceClass, d->bInterfaceSubClass),
		       d->bNumEndpoints);
		for (int e = 0; e < d->bNumEndpoints; e++)
			dump_endpoint(&d->endpoint[e]);
	}
}

int main(void)
{
	struct ff_dev d;
	int rc = ff_open(&d);
	if (rc != 0)
		return 1;

	printf("device  : %s %s\n", d.manufacturer, d.product);
	printf("serial  : %s\n", d.serial);
	printf("bcd_dev : 0x%04x\n", d.bcd_device);
	printf("bus/port: %u/%u\n", d.bus, d.port);
	printf("\n");

	struct libusb_config_descriptor *cfg = NULL;
	rc = libusb_get_active_config_descriptor(d.dev, &cfg);
	if (rc != 0) {
		fprintf(stderr, "libusb_get_active_config_descriptor: %s\n", ff_err(rc));
		ff_close(&d);
		return 1;
	}

	printf("active config %u  interfaces=%u  power=%umA\n",
	       cfg->bConfigurationValue, cfg->bNumInterfaces, cfg->MaxPower * 2);

	for (int i = 0; i < cfg->bNumInterfaces; i++)
		dump_interface(&cfg->interface[i]);

	libusb_free_config_descriptor(cfg);
	ff_close(&d);
	return 0;
}
