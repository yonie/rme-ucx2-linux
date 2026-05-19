/*
 * ucx2-stub-node.c — placeholder sink and source node factories.
 *
 * These exist so the Device's emitted object_info can reference real
 * factory names that load. Each factory creates a handle that exposes
 * a minimum spa_node interface (just so PipeWire's introspection
 * doesn't crash).
 *
 * Replaced by ucx2-sink.c / ucx2-source.c in a follow-up commit once
 * we wire the libusb engine in.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <spa/support/log.h>
#include <spa/support/plugin.h>
#include <spa/node/node.h>
#include <spa/node/io.h>
#include <spa/node/utils.h>
#include <spa/utils/names.h>
#include <spa/utils/result.h>
#include <spa/utils/string.h>
#include <spa/utils/type.h>

#define SPA_NAME_API_RME_UCX2_SINK    "api.rme.ucx2.sink"
#define SPA_NAME_API_RME_UCX2_SOURCE  "api.rme.ucx2.source"

struct stub_impl {
	struct spa_handle handle;
	struct spa_node   node;
	struct spa_hook_list hooks;
	struct spa_node_info info;
};

static int
stub_add_listener(void *object,
                  struct spa_hook *listener,
                  const struct spa_node_events *events,
                  void *data)
{
	struct stub_impl *this = object;
	struct spa_hook_list save;
	spa_return_val_if_fail(this != NULL && events != NULL, -EINVAL);

	spa_hook_list_isolate(&this->hooks, &save, listener, events, data);
	spa_node_emit_info(&this->hooks, &this->info);
	spa_hook_list_join(&this->hooks, &save);
	return 0;
}

static int stub_set_callbacks(void *o, const struct spa_node_callbacks *c, void *d)
{ (void)o; (void)c; (void)d; return 0; }
static int stub_sync(void *o, int seq) { (void)o; return seq; }
static int stub_enum_params(void *o, int s, uint32_t id, uint32_t st, uint32_t n,
                            const struct spa_pod *f)
{ (void)o; (void)s; (void)id; (void)st; (void)n; (void)f; return 0; }
static int stub_set_param(void *o, uint32_t id, uint32_t f, const struct spa_pod *p)
{ (void)o; (void)id; (void)f; (void)p; return -ENOTSUP; }
static int stub_set_io(void *o, uint32_t id, void *data, size_t size)
{ (void)o; (void)id; (void)data; (void)size; return 0; }
static int stub_send_command(void *o, const struct spa_command *c)
{ (void)o; (void)c; return 0; }
static int stub_add_port(void *o, enum spa_direction d, uint32_t id, const struct spa_dict *p)
{ (void)o; (void)d; (void)id; (void)p; return -ENOTSUP; }
static int stub_remove_port(void *o, enum spa_direction d, uint32_t id)
{ (void)o; (void)d; (void)id; return -ENOTSUP; }
static int stub_port_enum_params(void *o, int s, enum spa_direction d, uint32_t id,
                                 uint32_t pid, uint32_t st, uint32_t n,
                                 const struct spa_pod *f)
{ (void)o; (void)s; (void)d; (void)id; (void)pid; (void)st; (void)n; (void)f; return 0; }
static int stub_port_set_param(void *o, enum spa_direction d, uint32_t id, uint32_t pid,
                               uint32_t f, const struct spa_pod *p)
{ (void)o; (void)d; (void)id; (void)pid; (void)f; (void)p; return -ENOTSUP; }
static int stub_port_use_buffers(void *o, enum spa_direction d, uint32_t id, uint32_t f,
                                 struct spa_buffer **b, uint32_t n)
{ (void)o; (void)d; (void)id; (void)f; (void)b; (void)n; return -ENOTSUP; }
static int stub_port_set_io(void *o, enum spa_direction d, uint32_t id, uint32_t iid,
                            void *data, size_t size)
{ (void)o; (void)d; (void)id; (void)iid; (void)data; (void)size; return 0; }
static int stub_port_reuse_buffer(void *o, uint32_t id, uint32_t bid)
{ (void)o; (void)id; (void)bid; return 0; }
static int stub_process(void *o) { (void)o; return SPA_STATUS_OK; }

static const struct spa_node_methods stub_node_methods = {
	SPA_VERSION_NODE_METHODS,
	.add_listener     = stub_add_listener,
	.set_callbacks    = stub_set_callbacks,
	.sync             = stub_sync,
	.enum_params      = stub_enum_params,
	.set_param        = stub_set_param,
	.set_io           = stub_set_io,
	.send_command     = stub_send_command,
	.add_port         = stub_add_port,
	.remove_port      = stub_remove_port,
	.port_enum_params = stub_port_enum_params,
	.port_set_param   = stub_port_set_param,
	.port_use_buffers = stub_port_use_buffers,
	.port_set_io      = stub_port_set_io,
	.port_reuse_buffer = stub_port_reuse_buffer,
	.process          = stub_process,
};

static int
stub_get_interface(struct spa_handle *handle, const char *type, void **iface)
{
	struct stub_impl *this = (struct stub_impl *) handle;
	if (spa_streq(type, SPA_TYPE_INTERFACE_Node))
		*iface = &this->node;
	else
		return -ENOENT;
	return 0;
}

static int stub_clear(struct spa_handle *h) { (void)h; return 0; }

static size_t stub_get_size(const struct spa_handle_factory *f, const struct spa_dict *p)
{ (void)f; (void)p; return sizeof(struct stub_impl); }

static int
stub_init(const struct spa_handle_factory *factory,
          struct spa_handle *handle,
          const struct spa_dict *info,
          const struct spa_support *support,
          uint32_t n_support)
{
	(void)info; (void)support; (void)n_support;
	struct stub_impl *this = (struct stub_impl *) handle;
	memset(this, 0, sizeof(*this));
	/* set vtable AFTER memset (the memset would otherwise zero them). */
	handle->get_interface = stub_get_interface;
	handle->clear = stub_clear;

	this->node.iface = SPA_INTERFACE_INIT(
		SPA_TYPE_INTERFACE_Node, SPA_VERSION_NODE,
		&stub_node_methods, this);
	spa_hook_list_init(&this->hooks);

	this->info = SPA_NODE_INFO_INIT();
	this->info.max_input_ports  = 1;
	this->info.max_output_ports = 1;
	this->info.flags = SPA_NODE_FLAG_RT;

	(void)factory;
	return 0;
}

static const struct spa_interface_info stub_interfaces[] = {
	{ SPA_TYPE_INTERFACE_Node },
};

static int
stub_enum_interface_info(const struct spa_handle_factory *factory,
                         const struct spa_interface_info **info,
                         uint32_t *index)
{
	(void)factory;
	if (*index >= SPA_N_ELEMENTS(stub_interfaces)) return 0;
	*info = &stub_interfaces[(*index)++];
	return 1;
}

const struct spa_handle_factory spa_rme_ucx2_sink_factory = {
	SPA_VERSION_HANDLE_FACTORY,
	SPA_NAME_API_RME_UCX2_SINK,
	NULL,
	stub_get_size,
	stub_init,
	stub_enum_interface_info,
};

const struct spa_handle_factory spa_rme_ucx2_source_factory = {
	SPA_VERSION_HANDLE_FACTORY,
	SPA_NAME_API_RME_UCX2_SOURCE,
	NULL,
	stub_get_size,
	stub_init,
	stub_enum_interface_info,
};
