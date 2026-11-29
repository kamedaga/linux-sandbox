// SPDX-License-Identifier: GPL-2.0-only
/* Supplicant policy stays in Linux user space; this adapter owns its lifetime. */
#include "wifi_service.h"
#include "net_port.h"
#include "diagnostic.h"
#include <linux/capability.h>
#include <linux/errno.h>
#include <linux/if.h>
#include <linux/fcntl.h>
#include <linux/hex.h>
#include <linux/jiffies.h>
#include <linux/net.h>
#include <linux/netlink.h>
#include <net/netlink.h>
#include <linux/netdevice.h>
#include <linux/nl80211.h>
#include <linux/genetlink.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/un.h>
#include <net/net_namespace.h>

#define WIFI_CAPABILITIES (BIT_ULL(CAP_NET_ADMIN) | BIT_ULL(CAP_NET_RAW))
#define WIFI_REQUEST_MS 2000U
#define WIFI_START_MS 10000U

struct kobox_linux_wifi_service {
	struct kobox_linux_user_process *process;
	struct kobox_linux_wifi_control *control;
	struct kobox_linux_net_port *port;
	struct task_struct *owner;
	u32 pending_events;
	/* STATUS uses a separate, non-ATTACH socket. INFO never waits for a
	 * supplicant reply and cannot consume another command's response. */
	struct socket *bus_listener, *bus_peer;
	unsigned long next_attach;
	struct socket *status_socket;
	struct socket *wiphy_socket;
	u16 nl80211_id;
	u64 association_epoch, status_epoch;
	unsigned long status_deadline;
	bool status_pending, status_needed;
	char interface[IFNAMSIZ];
	char status_request[IFNAMSIZ + 16];
	char status_reply[KOBOX_WIFI_CONTROL_BYTES];
	char request[4097];
	bool failed, bound, configuration_applied;
};

static int validate_service(struct kobox_linux_wifi_service *service)
{
	if (!service || service->owner != current || irqs_disabled() || in_atomic())
		return -EINVAL;
	return service->failed || (!service->control && !service->bus_listener) ? -EPIPE : 0;
}

static int fail_service(struct kobox_linux_wifi_service *service, int error)
{
	service->failed = true;
	kobox_linux_net_port_wifi_authorize(service->port, false);
	return error < 0 ? error : -EPROTO;
}

static int process_alive(struct kobox_linux_wifi_service *service)
{
	struct kobox_linux_user_process_status status = {.size = sizeof(status)};
	int error = kobox_linux_user_process_status(service->process, &status);

	if (error)
		return error;
	return status.exited || status.launch_error ? (status.launch_error ?: -EPIPE) : 0;
}

static int startup_failure(struct kobox_linux_wifi_service *service,
	const char *phase, int error, bool empty_configuration)
{
	struct kobox_linux_user_process_status status = {.size = sizeof(status)};
	int observed = service->process ?
		kobox_linux_user_process_status(service->process, &status) : -ENODEV;

	kobox_linux_boot_diagnostic("wifi startup phase=%s error=%d status-query=%d exec=%u exited=%u launch=%d exit-code=%d signal=%d\n",
		phase, error, observed, status.exec_ready, status.exited,
		status.launch_error, status.exit_code, status.term_signal);
	/* Only the known empty bootstrap configuration is eligible. Never dump
	 * application output from a caller-provided network/credential config.
	 * Read once, with bounded records; diagnostics cannot prolong a timeout. */
	if (empty_configuration && service->process) {
		char bytes[1024];
		size_t length = 0, offset = 0;
		unsigned int records = 0;
		int result = kobox_linux_user_process_read_log(service->process, 0,
			bytes, sizeof(bytes), &length);

		kobox_linux_boot_diagnostic("wifi startup output-read=%d bytes=%zu\n", result, length);
		while (!result && offset < length && records++ < 8) {
			char line[161];
			size_t used = 0;

			while (offset < length && bytes[offset] != '\n') {
				unsigned char c = bytes[offset++];
				if (used < sizeof(line) - 1)
					line[used++] = c >= 32 && c < 127 ? c : '?';
			}
			if (offset < length) offset++;
			line[used] = 0;
			kobox_linux_boot_diagnostic("wifi startup output: %s\n", line);
		}
	}
	return error;
}

static int open_status_socket(struct kobox_linux_wifi_service *service)
{
	struct sockaddr_un local = {.sun_family = AF_UNIX};
	struct sockaddr_un remote = {.sun_family = AF_UNIX,
		.sun_path = "\0" KOBOX_WIFI_CONTROL_NAME};
	u8 random[16];
	int error = sock_create_kern(&init_net, AF_UNIX, SOCK_DGRAM, 0, &service->status_socket);

	if (error)
		return error;
	get_random_bytes(random, sizeof(random));
	memcpy(local.sun_path + 1, "status-", 7);
	bin2hex(local.sun_path + 8, random, sizeof(random));
	memzero_explicit(random, sizeof(random));
	/* Match upstream's padded abstract sockaddr length; mounts/fs stay put. */
	error = kernel_bind(service->status_socket, (struct sockaddr *)&local, sizeof(local));
	if (!error)
		error = kernel_connect(service->status_socket, (struct sockaddr *)&remote,
			sizeof(remote), O_NONBLOCK);
	return error;
}

static int open_bus_listener(struct kobox_linux_wifi_service *service)
{
	struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "\0" KOBOX_WIFI_BUS_NAME};
	int error = sock_create_kern(&init_net, AF_UNIX, SOCK_STREAM, 0, &service->bus_listener);

	if (!error)
		error = kernel_bind(service->bus_listener, (struct sockaddr *)&address,
			offsetof(struct sockaddr_un, sun_path) + sizeof(KOBOX_WIFI_BUS_NAME));
	if (!error)
		error = kernel_listen(service->bus_listener, 1);
	return error;
}

static void close_bus_peer(struct kobox_linux_wifi_service *service)
{
	if (service->bus_peer) {
		sock_release(service->bus_peer);
		service->bus_peer = NULL;
	}
}

static int exchange_bus(struct kobox_linux_wifi_service *service,
	const u8 *input, size_t length, u8 *reply, size_t capacity, size_t *received)
{
	u32 consumed = 0;
	struct msghdr message = {.msg_flags = MSG_DONTWAIT | MSG_NOSIGNAL};
	struct kvec vector;
	int count;

	if (!service->bus_listener)
		return -EOPNOTSUPP;
	if (capacity <= sizeof(consumed))
		return -EMSGSIZE;
	if (!service->bus_peer) {
		struct socket *peer = NULL;
		int error = kernel_accept(service->bus_listener, &peer, O_NONBLOCK);

		if (error)
			return error;
		service->bus_peer = peer;
	}
	if (length) {
		vector = (struct kvec){.iov_base = (void *)input, .iov_len = length};
		count = kernel_sendmsg(service->bus_peer, &message, &vector, 1, length);
		if (count < 0 && count != -EAGAIN)
			goto disconnected;
		if (count > 0)
			consumed = count;
	}
	vector = (struct kvec){.iov_base = reply + sizeof(consumed),
		.iov_len = capacity - sizeof(consumed)};
	count = kernel_recvmsg(service->bus_peer, &message, &vector, 1, vector.iov_len, MSG_DONTWAIT);
	if (!count || (count < 0 && count != -EAGAIN))
		goto disconnected;
	memcpy(reply, &consumed, sizeof(consumed));
	*received = sizeof(consumed) + max(count, 0);
	return 0;
disconnected:
	close_bus_peer(service);
	return -EPIPE;
}

static int poll_control_events(struct kobox_linux_wifi_service *service)
{
	u32 events;
	int error = kobox_linux_wifi_control_events(service->control, &events);

	if (error)
		return error;
	service->pending_events |= events;
	if (events & (KOBOX_WIFI_CONNECTED | KOBOX_WIFI_DISCONNECTED | KOBOX_WIFI_AUTH_FAILED)) {
		service->association_epoch++;
		service->status_needed = true;
		/* Down wins until a STATUS for this exact observation epoch is
		 * received. Never authorize a new association from an older reply. */
		if (events & KOBOX_WIFI_CONNECTED)
			kobox_linux_net_port_wifi_association(service->port);
		else
			kobox_linux_net_port_wifi_authorize(service->port, false);
	}
	return 0;
}

int kobox_linux_wifi_service_poll_events(struct kobox_linux_wifi_service *service)
{
	int error = validate_service(service), completed = -1;
	u64 epoch = 0;
	bool have_reply = false;

	if (error)
		return error;
	error = process_alive(service);
	if (!error && !service->control) {
		if (!service->bus_peer || time_before(jiffies, service->next_attach))
			return 0;
		service->next_attach = jiffies + msecs_to_jiffies(250);
		error = kobox_linux_wifi_control_open(service->process, &service->control, 20);
		if (error == -ETIMEDOUT)
			return 0;
		if (!error)
			error = open_status_socket(service);
		if (!error)
			service->status_needed = true;
	}
	if (!error)
		error = poll_control_events(service);
	if (error)
		return fail_service(service, error);
	if (!service->status_socket)
		return fail_service(service, -EPIPE);
	if (service->status_pending) {
		struct msghdr message = {};
		struct kvec vector = {.iov_base = service->status_reply,
			.iov_len = sizeof(service->status_reply)};
		int received = kernel_recvmsg(service->status_socket, &message, &vector, 1,
			sizeof(service->status_reply), MSG_DONTWAIT);

		if (received >= 0) {
			service->status_pending = false;
			if (message.msg_flags & MSG_TRUNC)
				return fail_service(service, -EMSGSIZE);
			completed = kobox_wifi_status_completed(service->status_reply, received);
			memzero_explicit(service->status_reply, sizeof(service->status_reply));
			have_reply = true;
			epoch = service->status_epoch;
		} else if (received != -EAGAIN) {
			return fail_service(service, received);
		} else if (time_after_eq(jiffies, service->status_deadline)) {
			return fail_service(service, -ETIMEDOUT);
		}
	}
	/* A disconnect/roam may arrive between STATUS processing and its reply.
	 * Recheck the monitor socket before publishing that snapshot's authority. */
	error = poll_control_events(service);
	if (error)
		return fail_service(service, error);
	if (have_reply) {
		if (epoch == service->association_epoch) {
			if (completed < 0)
				return fail_service(service, completed);
			kobox_linux_net_port_wifi_authorize(service->port,
				completed == 1 && service->configuration_applied);
		} else {
			/* An obsolete STATUS may even say FAIL during removal/roam.
			 * Consume it without confusing it with this epoch's result. */
			service->status_needed = true;
		}
	}
	if (service->status_needed && !service->status_pending) {
		struct msghdr message = {.msg_flags = MSG_DONTWAIT | MSG_NOSIGNAL};
		size_t length = strlen(service->status_request);
		struct kvec vector = {.iov_base = service->status_request, .iov_len = length};
		int sent = kernel_sendmsg(service->status_socket, &message, &vector, 1, length);

		if (sent == -EAGAIN)
			return 0;
		if (sent < 0 || sent != length)
			return fail_service(service, sent < 0 ? sent : -EIO);
		service->status_pending = true;
		service->status_needed = false;
		service->status_epoch = service->association_epoch;
		service->status_deadline = jiffies + msecs_to_jiffies(WIFI_REQUEST_MS);
	}
	return 0;
}

int kobox_linux_wifi_service_monitor(void *opaque)
{
	struct kobox_linux_wifi_service *service = opaque;
	int error = validate_service(service);

	if (error)
		return error;
	if (!service->status_pending)
		service->status_needed = true;
	return kobox_linux_wifi_service_poll_events(service);
}

int kobox_linux_wifi_service_open(struct kobox_linux_wifi_service **out,
	struct kobox_linux_net_port *port,
	const struct kobox_linux_user_process_config *input)
{
	struct kobox_linux_wifi_service *service;
	struct kobox_linux_user_process_config config;
	const char *argv[10];
	bool program = false, configuration = false, empty_configuration = false;
	size_t index, received;
	char reply[16];
	int error;

	if (!out || *out || !port || !input || input->size != sizeof(*input) ||
	    !input->files || !input->file_count || input->file_count > 64 ||
	    input->capability_mask != WIFI_CAPABILITIES || irqs_disabled() || in_atomic())
		return -EINVAL;
	for (index = 0; index < input->file_count; ++index) {
		const struct kobox_linux_user_process_file *file = &input->files[index];

		if (!file->path)
			return -EINVAL;
		if (!strcmp(file->path, KOBOX_WIFI_PROGRAM))
			program = file->mode == 0755 && file->data && file->size;
		if (!strcmp(file->path, KOBOX_WIFI_CONFIG)) {
			configuration = file->mode == 0600 && file->data && file->size &&
				file->size <= KOBOX_WIFI_CONFIG_MAX;
			empty_configuration = configuration && file->size == sizeof("update_config=0\n") - 1 &&
				!memcmp(file->data, "update_config=0\n", sizeof("update_config=0\n") - 1);
		}
	}
	if (!program || !configuration)
		return -EINVAL;
	service = kzalloc(sizeof(*service), GFP_KERNEL);
	if (!service)
		return -ENOMEM;
	service->port = port;
	service->owner = current;
	service->configuration_applied = true;
	error = kobox_linux_net_port_name(port, service->interface, sizeof(service->interface));
	if (error)
		goto free;
	error = kobox_linux_net_port_wifi_bind(port, service);
	if (error)
		goto free;
	service->bound = true;
	*out = service;
	kobox_linux_net_port_wifi_authorize(port, false);
	snprintf(service->status_request, sizeof(service->status_request),
		"IFNAME=%s STATUS", service->interface);
	argv[0] = KOBOX_WIFI_PROGRAM;
	argv[1] = "-Dnl80211";
	argv[2] = "-i";
	argv[3] = service->interface;
	argv[4] = "-c";
	argv[5] = KOBOX_WIFI_CONFIG;
	argv[6] = "-g";
	argv[7] = KOBOX_WIFI_CONTROL_ARGUMENT;
	argv[8] = NULL;
	for (index = 0; input->envp && input->envp[index]; ++index) {
		if (strcmp(input->envp[index], KOBOX_WIFI_BUS_ENV))
			continue;
		error = open_bus_listener(service);
		if (error)
			return error;
		argv[8] = "-u";
		argv[9] = NULL;
		break;
	}
	config = *input;
	config.argv = argv;
	error = kobox_linux_user_process_spawn(&config, &service->process);
	if (error)
		return startup_failure(service, "spawn", error, empty_configuration);
	kobox_linux_boot_diagnostic("wifi startup phase=spawned\n");
	/* netd can only relay the initial bus authentication after NIC startup. */
	if (service->bus_listener)
		return 0;
	error = kobox_linux_wifi_control_open(service->process, &service->control, WIFI_START_MS);
	if (error)
		return startup_failure(service, "control-open", error, empty_configuration);
	kobox_linux_boot_diagnostic("wifi startup phase=control-ready\n");
	error = kobox_linux_wifi_control_request(service->control, "PING", 4,
		reply, sizeof(reply), &received, WIFI_REQUEST_MS);
	if (!error && (received != 5 || memcmp(reply, "PONG\n", 5)))
		error = -EPROTO;
	if (!error)
		error = open_status_socket(service);
	if (!error)
		error = kobox_linux_wifi_service_monitor(service);
	return error ? startup_failure(service, "ping-status", error, empty_configuration) : 0;
free:
	kfree(service);
	return error;
}

/* Query the controller in the same namespace as the bound wireless device.
 * A private unicast socket keeps replies separate from supplicant events. */
static int wifi_family(struct kobox_linux_wifi_service *service, void *reply, size_t capacity, size_t *received)
{
	struct {
		struct nlmsghdr header;
		struct genlmsghdr generic;
		struct nlattr attribute;
		char name[NLA_ALIGN(sizeof("nl80211"))];
	} request = {
		.header = {.nlmsg_len = sizeof(request), .nlmsg_type = GENL_ID_CTRL,
			.nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = 1},
		.generic = {.cmd = CTRL_CMD_GETFAMILY, .version = 1},
		.attribute = {.nla_len = NLA_HDRLEN + sizeof("nl80211"),
			.nla_type = CTRL_ATTR_FAMILY_NAME},
		.name = "nl80211",
	};
	struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
	struct msghdr send = {.msg_name = &kernel, .msg_namelen = sizeof(kernel)};
	struct msghdr receive = {};
	struct kvec vector = {.iov_base = &request, .iov_len = sizeof(request)};
	struct socket *socket;
	int result;

	if (!reply || !received || !capacity)
		return -EINVAL;
	*received = 0;
	result = sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_GENERIC, &socket);
	if (result)
		return result;
	result = kernel_sendmsg(socket, &send, &vector, 1, sizeof(request));
	if (result != sizeof(request)) {
		if (result >= 0)
			result = -EIO;
		goto out;
	}
	vector.iov_base = reply;
	vector.iov_len = capacity;
	result = kernel_recvmsg(socket, &receive, &vector, 1, capacity, MSG_DONTWAIT);
	if (result < 0)
		goto out;
	if (receive.msg_flags & MSG_TRUNC) {
		result = -EMSGSIZE;
		goto out;
	}
	struct nlmsghdr *header = reply;
	if (nlmsg_ok(header, result) && header->nlmsg_type == GENL_ID_CTRL &&
	    nlmsg_len(header) >= GENL_HDRLEN) {
		struct nlattr *id = nlmsg_find_attr(header, GENL_HDRLEN, CTRL_ATTR_FAMILY_ID);
		if (id && nla_len(id) == sizeof(u16))
			service->nl80211_id = nla_get_u16(id);
	}
	*received = result;
	result = 0;
out:
	sock_release(socket);
	return result;
}

static void close_wiphy(struct kobox_linux_wifi_service *service)
{
	if (service->wiphy_socket) {
		sock_release(service->wiphy_socket);
		service->wiphy_socket = NULL;
	}
}

static int start_radio_query(struct kobox_linux_wifi_service *service, bool interface)
{
	struct {
		struct nlmsghdr header;
		struct genlmsghdr generic;
		struct nlattr index_attribute;
		u32 index;
		struct nlattr split;
	} request = {
		.header = {.nlmsg_len = sizeof(request), .nlmsg_type = service->nl80211_id,
			.nlmsg_flags = NLM_F_REQUEST | (interface ? NLM_F_ACK : NLM_F_DUMP), .nlmsg_seq = 1},
		.generic = {.cmd = interface ? NL80211_CMD_GET_INTERFACE : NL80211_CMD_GET_WIPHY},
		.index_attribute = {.nla_len = NLA_HDRLEN + sizeof(u32), .nla_type = NL80211_ATTR_IFINDEX},
		.split = {.nla_len = NLA_HDRLEN, .nla_type = NL80211_ATTR_SPLIT_WIPHY_DUMP},
	};
	struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
	struct msghdr send = {.msg_name = &kernel, .msg_namelen = sizeof(kernel)};
	struct kvec vector = {.iov_base = &request, .iov_len = sizeof(request)};
	struct net_device *device;
	int result;

	close_wiphy(service);
	if (!service->nl80211_id)
		return -ENOENT;
	device = dev_get_by_name(&init_net, service->interface);
	if (!device)
		return -ENODEV;
	if (interface) {
		request.header.nlmsg_len -= sizeof(request.split);
		vector.iov_len = request.header.nlmsg_len;
	}
	request.index = device->ifindex;
	dev_put(device);
	result = sock_create_kern(&init_net, AF_NETLINK, SOCK_RAW, NETLINK_GENERIC, &service->wiphy_socket);
	if (result)
		return result;
	result = kernel_sendmsg(service->wiphy_socket, &send, &vector, 1, vector.iov_len);
	if (result == vector.iov_len)
		return 0;
	close_wiphy(service);
	return result < 0 ? result : -EIO;
}

static int read_wiphy(struct kobox_linux_wifi_service *service, void *reply,
	size_t capacity, size_t *received)
{
	struct msghdr message = {};
	struct kvec vector = {.iov_base = reply, .iov_len = capacity};
	int result;

	if (!service->wiphy_socket)
		return -ENOTCONN;
	result = kernel_recvmsg(service->wiphy_socket, &message, &vector, 1, capacity, MSG_DONTWAIT);
	if (result >= 0 && !(message.msg_flags & MSG_TRUNC)) {
		*received = result;
		return 0;
	}
	close_wiphy(service);
	return result < 0 ? result : -EMSGSIZE;
}

int kobox_linux_wifi_service_request(struct kobox_linux_wifi_service *service,
	const void *request, size_t length, void *reply, size_t capacity, size_t *received)
{
	size_t qualified_length;
	int error = validate_service(service);

	if (error)
		return error;
	if (!request || !reply || !received)
		return -EINVAL;
	if (length == sizeof(KOBOX_WIFI_BUS_MANAGED) - 1 &&
	    !memcmp(request, KOBOX_WIFI_BUS_MANAGED, length)) {
		if (!capacity)
			return -EMSGSIZE;
		*(u8 *)reply = !!service->bus_listener;
		*received = 1;
		return 0;
	}
	if (length >= sizeof(KOBOX_WIFI_BUS_EXCHANGE) - 1 &&
	    !memcmp(request, KOBOX_WIFI_BUS_EXCHANGE, sizeof(KOBOX_WIFI_BUS_EXCHANGE) - 1))
		return exchange_bus(service, (const u8 *)request + sizeof(KOBOX_WIFI_BUS_EXCHANGE) - 1,
			length - (sizeof(KOBOX_WIFI_BUS_EXCHANGE) - 1), reply, capacity, received);
	if (length == sizeof(KOBOX_WIFI_BUS_RESET) - 1 &&
	    !memcmp(request, KOBOX_WIFI_BUS_RESET, length)) {
		close_bus_peer(service);
		*received = 0;
		return 0;
	}
	if (length == sizeof(KOBOX_WIFI_NL80211_FAMILY) - 1 &&
	    !memcmp(request, KOBOX_WIFI_NL80211_FAMILY, length))
		return wifi_family(service, reply, capacity, received);
	if (length == sizeof(KOBOX_WIFI_WIPHY_CLOSE) - 1 &&
	    !memcmp(request, KOBOX_WIFI_WIPHY_CLOSE, length)) {
		close_wiphy(service);
		*received = 0;
		return 0;
	}
	if (length == sizeof(KOBOX_WIFI_WIPHY_START) - 1 &&
	    !memcmp(request, KOBOX_WIFI_WIPHY_START, length)) {
		error = start_radio_query(service, false);
		return error ?: read_wiphy(service, reply, capacity, received);
	}
	if (length == sizeof(KOBOX_WIFI_INTERFACE_START) - 1 &&
	    !memcmp(request, KOBOX_WIFI_INTERFACE_START, length)) {
		error = start_radio_query(service, true);
		return error ?: read_wiphy(service, reply, capacity, received);
	}
	if (length == sizeof(KOBOX_WIFI_WIPHY_NEXT) - 1 &&
	    !memcmp(request, KOBOX_WIFI_WIPHY_NEXT, length))
		return read_wiphy(service, reply, capacity, received);
	if (!service->control)
		return -EAGAIN;
 /* PS experiments use the normal nl80211 path in the unmodified
  * supplicant; boot defaults and firmware dynamic-PS policy stay intact. */
 const char *ps_request=kobox_wifi_perf_ps_request(request,length);
 if(ps_request){request=ps_request;length=8;}
 else {
  error=kobox_linux_net_port_perf_request(service->port,request,length,reply,capacity,received);
  if(error)return error>0?0:error;
 }
	error = kobox_wifi_qualify_request(service->interface, request, length,
		service->request, sizeof(service->request), &qualified_length);
	if (error)
		return error;
	if ((length == 10 && !memcmp(request, "DISCONNECT", 10)) ||
	    (length == 9 && (!memcmp(request, "TERMINATE", 9) || !memcmp(request, "RECONNECT", 9))) ||
	    (length == 11 && !memcmp(request, "REASSOCIATE", 11)))
		kobox_linux_net_port_wifi_authorize(service->port, false);
	error = kobox_linux_wifi_control_request(service->control, service->request, qualified_length,
		reply, capacity, received, WIFI_REQUEST_MS);
	memzero_explicit(service->request, sizeof(service->request));
	if (error && error != -EINVAL)
		return fail_service(service, error);
	return error ?: kobox_linux_wifi_service_poll_events(service);
}

int kobox_linux_wifi_service_configure(struct kobox_linux_wifi_service *service,
	const void *config, size_t length)
{
	char request[IFNAMSIZ + 24], reply[16];
	size_t received;
	int error = validate_service(service);

	if (error)
		return error;
	if (service->bus_listener)
		return -EBUSY;
	if (!config || !length || length > KOBOX_WIFI_CONFIG_MAX || memchr(config, 0, length))
		return -EINVAL;
	kobox_linux_net_port_wifi_authorize(service->port, false);
	service->configuration_applied = false;
	service->association_epoch++;
	service->status_needed = true;
	error = kobox_linux_user_process_replace_file(service->process, KOBOX_WIFI_CONFIG, config, length);
	if (error)
		return error;
	snprintf(request, sizeof(request), "IFNAME=%s RECONFIGURE", service->interface);
	error = kobox_linux_wifi_control_request(service->control, request, strlen(request),
		reply, sizeof(reply), &received, WIFI_REQUEST_MS);
	if (error)
		return fail_service(service, error);
	if (received != 3 || memcmp(reply, "OK\n", 3))
		return -EINVAL;
	/* Reloading policy preserves supplicant's explicit disconnected state. */
	snprintf(request, sizeof(request), "IFNAME=%s RECONNECT", service->interface);
	error = kobox_linux_wifi_control_request(service->control, request, strlen(request),
		reply, sizeof(reply), &received, WIFI_REQUEST_MS);
	if (error)
		return fail_service(service, error);
	if (received != 3 || memcmp(reply, "OK\n", 3))
		return -EINVAL;
	service->configuration_applied = true;
	return kobox_linux_wifi_service_poll_events(service);
}

int kobox_linux_wifi_service_events(struct kobox_linux_wifi_service *service, u32 *events)
{
	int error = validate_service(service);

	if (error)
		return error;
	if (!events)
		return -EINVAL;
	error = kobox_linux_wifi_service_poll_events(service);
	if (error)
		return error;
	*events = service->pending_events;
	service->pending_events = 0;
	return 0;
}

int kobox_linux_wifi_service_close(struct kobox_linux_wifi_service *service)
{
	int error;

	if (!service || service->owner != current || irqs_disabled() || in_atomic())
		return -EINVAL;
	kobox_linux_net_port_wifi_authorize(service->port, false);
	/* Stop must prove task/binding/native drain. A failed stop preserves the
	 * control, program, port and driver modules for process-level retirement. */
	if (service->process) {
		error = kobox_linux_user_process_stop(service->process, 2000, 2000);
		if (error)
			return error;
	}
	close_wiphy(service);
	close_bus_peer(service);
	if (service->bus_listener)
		sock_release(service->bus_listener);
	if (service->status_socket) {
		sock_release(service->status_socket);
		service->status_socket = NULL;
	}
	if (service->control) {
		error = kobox_linux_wifi_control_close(service->control);
		if (error)
			return error;
		service->control = NULL;
	}
	if (service->process) {
		error = kobox_linux_user_process_destroy(service->process);
		if (error)
			return error;
		service->process = NULL;
	}
	if (service->bound) {
		error = kobox_linux_net_port_wifi_bind(service->port, NULL);
		if (error)
			return error;
	}
	kfree(service);
	return 0;
}
