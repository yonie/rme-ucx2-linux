/*
 * libspa-rme-ucx2.so — SPA plugin for the RME Fireface UCX II.
 *
 * Exposes three factories:
 *   api.rme.ucx2.device — the Device handle (one per UCX II) that
 *                         emits object_info for its sink + source
 *                         child nodes.
 *   api.rme.ucx2.sink   — the audio sink node (PipeWire writes audio
 *                         here, libusb pushes it to EP 0x0e).
 *   api.rme.ucx2.source — the audio source node (libusb reads from
 *                         EP 0x8f, PipeWire reads from here).
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>

#include <spa/support/plugin.h>
#include <spa/support/log.h>

extern const struct spa_handle_factory spa_rme_ucx2_device_factory;
extern const struct spa_handle_factory spa_rme_ucx2_sink_factory;
extern const struct spa_handle_factory spa_rme_ucx2_source_factory;

SPA_LOG_TOPIC_ENUM_DEFINE_REGISTERED;

SPA_EXPORT
int spa_handle_factory_enum(const struct spa_handle_factory **factory, uint32_t *index)
{
	spa_return_val_if_fail(factory != NULL, -EINVAL);
	spa_return_val_if_fail(index != NULL, -EINVAL);

	switch (*index) {
	case 0:
		*factory = &spa_rme_ucx2_device_factory;
		break;
	case 1:
		*factory = &spa_rme_ucx2_sink_factory;
		break;
	case 2:
		*factory = &spa_rme_ucx2_source_factory;
		break;
	default:
		return 0;
	}
	(*index)++;
	return 1;
}
