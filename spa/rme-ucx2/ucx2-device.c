/*
 * ucx2-device.c — SPA Device handle representing the RME Fireface UCX II.
 *
 * Emits info + object_info for the device itself plus its sink and
 * source child nodes. WirePlumber listens to these and creates the
 * corresponding Node objects (using our sink/source factories) so the
 * device appears in GNOME Sound Settings as a single hardware unit.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <spa/support/log.h>
#include <spa/support/plugin.h>
#include <spa/monitor/device.h>
#include <spa/monitor/utils.h>
#include <spa/node/node.h>
#include <spa/node/keys.h>
#include <spa/utils/keys.h>
#include <spa/utils/names.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>
#include <spa/utils/type.h>

#define SPA_NAME_API_RME_UCX2_DEVICE  "api.rme.ucx2.device"
#define SPA_NAME_API_RME_UCX2_SINK    "api.rme.ucx2.sink"
#define SPA_NAME_API_RME_UCX2_SOURCE  "api.rme.ucx2.source"

#undef SPA_LOG_TOPIC_DEFAULT
#define SPA_LOG_TOPIC_DEFAULT &log_topic
SPA_LOG_TOPIC_DEFINE_STATIC(log_topic, "spa.rme.ucx2.device");

struct impl {
	struct spa_handle handle;
	struct spa_device device;
	struct spa_log *log;
	struct spa_hook_list hooks;

	struct spa_device_info info;
	uint32_t info_all;
};

/* Emit one object_info describing a child node (sink or source). */
static void
emit_node(struct impl *this, uint32_t id, const char *factory_name,
          const char *name, const char *description)
{
	struct spa_device_object_info info;
	struct spa_dict_item items[8];
	uint32_t n_items = 0;

	info = SPA_DEVICE_OBJECT_INFO_INIT();
	info.type          = SPA_TYPE_INTERFACE_Node;
	info.factory_name  = factory_name;
	info.change_mask   = SPA_DEVICE_OBJECT_CHANGE_MASK_PROPS;

	items[n_items++] = SPA_DICT_ITEM_INIT(SPA_KEY_NODE_NAME,        name);
	items[n_items++] = SPA_DICT_ITEM_INIT(SPA_KEY_NODE_DESCRIPTION, description);
	items[n_items++] = SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_API,       "rme-ucx2");
	items[n_items++] = SPA_DICT_ITEM_INIT(SPA_KEY_MEDIA_CLASS,
		strstr(factory_name, ".sink") ? "Audio/Sink" : "Audio/Source");

	info.props = &SPA_DICT_INIT(items, n_items);
	spa_device_emit_object_info(&this->hooks, id, &info);
}

static void
emit_info(struct impl *this, bool full)
{
	if (full)
		this->info.change_mask = this->info_all;

	if (this->info.change_mask) {
		spa_device_emit_info(&this->hooks, &this->info);
		this->info.change_mask = 0;
	}
}

static int
impl_add_listener(void *object,
                  struct spa_hook *listener,
                  const struct spa_device_events *events,
                  void *data)
{
	struct impl *this = object;
	struct spa_hook_list save;

	spa_return_val_if_fail(this != NULL, -EINVAL);
	spa_return_val_if_fail(events != NULL, -EINVAL);

	spa_hook_list_isolate(&this->hooks, &save, listener, events, data);
	emit_info(this, true);
	emit_node(this, 0, SPA_NAME_API_RME_UCX2_SINK,
	          "rme-ucx2.sink", "RME Fireface UCX II Sink");
	emit_node(this, 1, SPA_NAME_API_RME_UCX2_SOURCE,
	          "rme-ucx2.source", "RME Fireface UCX II Source");
	spa_hook_list_join(&this->hooks, &save);
	return 0;
}

static int impl_sync(void *object, int seq) { (void)object; return seq; }

static int
impl_enum_params(void *object, int seq, uint32_t id, uint32_t start, uint32_t num,
                 const struct spa_pod *filter)
{
	(void)object; (void)seq; (void)id; (void)start; (void)num; (void)filter;
	return 0;
}

static int
impl_set_param(void *object, uint32_t id, uint32_t flags, const struct spa_pod *param)
{
	(void)object; (void)id; (void)flags; (void)param;
	return -ENOTSUP;
}

static const struct spa_device_methods impl_device_methods = {
	SPA_VERSION_DEVICE_METHODS,
	.add_listener = impl_add_listener,
	.sync         = impl_sync,
	.enum_params  = impl_enum_params,
	.set_param    = impl_set_param,
};

/* spa_handle methods */

static int
impl_get_interface(struct spa_handle *handle, const char *type, void **iface)
{
	struct impl *this;
	spa_return_val_if_fail(handle != NULL, -EINVAL);
	spa_return_val_if_fail(iface  != NULL, -EINVAL);

	this = (struct impl *) handle;
	if (spa_streq(type, SPA_TYPE_INTERFACE_Device))
		*iface = &this->device;
	else
		return -ENOENT;
	return 0;
}

static int impl_clear(struct spa_handle *handle) { (void)handle; return 0; }

static size_t
impl_get_size(const struct spa_handle_factory *factory, const struct spa_dict *params)
{
	(void)factory; (void)params;
	return sizeof(struct impl);
}

static int
impl_init(const struct spa_handle_factory *factory,
          struct spa_handle *handle,
          const struct spa_dict *info,
          const struct spa_support *support,
          uint32_t n_support)
{
	struct impl *this;
	(void)factory; (void)info;

	spa_return_val_if_fail(handle != NULL, -EINVAL);

	this = (struct impl *) handle;
	memset(this, 0, sizeof(*this));

	handle->get_interface = impl_get_interface;
	handle->clear         = impl_clear;

	this->log = spa_support_find(support, n_support, SPA_TYPE_INTERFACE_Log);
	spa_log_topic_init(this->log, &log_topic);

	this->device.iface = SPA_INTERFACE_INIT(
		SPA_TYPE_INTERFACE_Device,
		SPA_VERSION_DEVICE,
		&impl_device_methods, this);
	spa_hook_list_init(&this->hooks);

	this->info_all = SPA_DEVICE_CHANGE_MASK_FLAGS | SPA_DEVICE_CHANGE_MASK_PROPS;
	this->info     = SPA_DEVICE_INFO_INIT();
	this->info.flags = 0;

	/* static so the dict has program lifetime — info.props is
	 * referenced beyond this function's return. */
	static const struct spa_dict_item dev_items[] = {
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_API,         "rme-ucx2"),
		SPA_DICT_ITEM_INIT(SPA_KEY_MEDIA_CLASS,        "Audio/Device"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_NAME,        "rme-ucx2"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_NICK,        "UCX II"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_DESCRIPTION, "RME Fireface UCX II"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_VENDOR_ID,   "0x2a39"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_VENDOR_NAME, "RME"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_PRODUCT_ID,  "0x3f82"),
		SPA_DICT_ITEM_INIT(SPA_KEY_DEVICE_PRODUCT_NAME, "Fireface UCX II"),
	};
	static const struct spa_dict dev_dict = SPA_DICT_INIT_ARRAY(dev_items);
	this->info.props = &dev_dict;
	return 0;
}

static const struct spa_interface_info impl_interfaces[] = {
	{ SPA_TYPE_INTERFACE_Device, },
};

static int
impl_enum_interface_info(const struct spa_handle_factory *factory,
                         const struct spa_interface_info **info,
                         uint32_t *index)
{
	(void)factory;
	spa_return_val_if_fail(info  != NULL, -EINVAL);
	spa_return_val_if_fail(index != NULL, -EINVAL);
	if (*index >= SPA_N_ELEMENTS(impl_interfaces))
		return 0;
	*info = &impl_interfaces[(*index)++];
	return 1;
}

const struct spa_handle_factory spa_rme_ucx2_device_factory = {
	SPA_VERSION_HANDLE_FACTORY,
	SPA_NAME_API_RME_UCX2_DEVICE,
	NULL,
	impl_get_size,
	impl_init,
	impl_enum_interface_info,
};
