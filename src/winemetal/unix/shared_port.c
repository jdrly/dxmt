#include "shared_port.h"
#include "../winemetal_thunks.h"
#include <bootstrap.h>
#include <dispatch/dispatch.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Private API to register a mach port with the bootstrap server */
extern kern_return_t bootstrap_register2(mach_port_t bp, name_t service_name, mach_port_t sp, uint64_t flags);

/* How long an open waits for the publishing process to answer */
#define SHARED_PORT_TIMEOUT_MS 2000

struct shared_port_request {
  mach_msg_header_t header;
  uint64_t id;
};

struct shared_port_reply {
  mach_msg_header_t header;
  mach_msg_body_t body;
  mach_msg_port_descriptor_t port;
};

struct shared_port_entry {
  uint64_t id;
  mach_port_t port;
};

static pthread_mutex_t broker_lock = PTHREAD_MUTEX_INITIALIZER;
static mach_port_t broker_port = MACH_PORT_NULL;
static uint64_t broker_id;
static uint64_t broker_next_id = 1;
static struct shared_port_entry *broker_entries;
static size_t broker_entry_count;
static size_t broker_entry_capacity;

static struct shared_port_entry *
find_entry(uint64_t id) {
  for (size_t i = 0; i < broker_entry_count; i++) {
    if (broker_entries[i].id == id)
      return &broker_entries[i];
  }
  return NULL;
}

static void
answer_request(struct shared_port_request *request) {
  mach_msg_header_t *header = &request->header;
  struct shared_port_reply reply;
  struct shared_port_entry *entry;
  kern_return_t kr;

  if (header->msgh_id != SHARED_PORT_REQUEST_ID || header->msgh_size != sizeof(*request) ||
      (header->msgh_bits & MACH_MSGH_BITS_COMPLEX) ||
      MACH_MSGH_BITS_REMOTE(header->msgh_bits) != MACH_MSG_TYPE_MOVE_SEND_ONCE ||
      !MACH_PORT_VALID(header->msgh_remote_port)) {
    mach_msg_destroy(header);
    return;
  }

  memset(&reply, 0, sizeof(reply));
  reply.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX;
  reply.header.msgh_size = sizeof(reply);
  reply.header.msgh_remote_port = header->msgh_remote_port;
  reply.header.msgh_local_port = MACH_PORT_NULL;
  reply.header.msgh_id = SHARED_PORT_REPLY_ID;
  reply.body.msgh_descriptor_count = 1;
  reply.port.type = MACH_MSG_PORT_DESCRIPTOR;
  reply.port.disposition = MACH_MSG_TYPE_COPY_SEND;

  /* Held across the send, so that a revoke cannot deallocate the right
     while the kernel copies it. A send to a send-once right does not block. */
  pthread_mutex_lock(&broker_lock);
  entry = find_entry(request->id);
  reply.port.name = entry ? entry->port : MACH_PORT_NULL;
  kr = mach_msg(&reply.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(reply), 0, MACH_PORT_NULL, 0,
                MACH_PORT_NULL);
  pthread_mutex_unlock(&broker_lock);
  if (kr == MACH_SEND_INVALID_DEST || kr == MACH_SEND_TIMED_OUT)
    mach_msg_destroy(&reply.header);
}

static void
broker_receive(void *context) {
  struct {
    struct shared_port_request request;
    mach_msg_trailer_t trailer;
  } msg;
  kern_return_t kr;

  (void)context;
  for (;;) {
    memset(&msg, 0, sizeof(msg));
    kr = mach_msg(&msg.request.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), broker_port, 0,
                  MACH_PORT_NULL);
    /* A message too large for the buffer has been dropped by the kernel */
    if (kr == MACH_RCV_TOO_LARGE)
      continue;
    if (kr != MACH_MSG_SUCCESS)
      return;
    answer_request(&msg.request);
  }
}

/* Called with broker_lock held */
static bool
broker_start(void) {
  mach_port_t port = MACH_PORT_NULL, bp = MACH_PORT_NULL;
  dispatch_queue_t queue;
  dispatch_source_t source;
  name_t service;
  uint64_t id;
  kern_return_t kr;

  if (MACH_PORT_VALID(broker_port))
    return true;

  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS)
    return false;
  if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    return false;
  }
  arc4random_buf(&id, sizeof(id));
  snprintf(service, sizeof(service), SHARED_PORT_PREFIX "%016" PRIx64, id);

  kr = task_get_bootstrap_port(mach_task_self(), &bp);
  if (kr == KERN_SUCCESS) {
    kr = bootstrap_register2(bp, service, port, 0);
    mach_port_deallocate(mach_task_self(), bp);
  }
  /* The bootstrap server holds its own send right */
  mach_port_deallocate(mach_task_self(), port);
  if (kr != KERN_SUCCESS) {
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    return false;
  }

  queue = dispatch_queue_create("dxmt.shared-port", DISPATCH_QUEUE_SERIAL);
  source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, queue);
  dispatch_release(queue);
  if (!source) {
    mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1);
    return false;
  }
  broker_port = port;
  broker_id = id;
  dispatch_source_set_event_handler_f(source, broker_receive);
  /* The source lives as long as the process; its receive right dies with it,
     and the bootstrap server then drops the name. */
  dispatch_resume(source);
  return true;
}

static bool
parse_hex16(const char *s, uint64_t *out) {
  uint64_t value = 0;
  for (int i = 0; i < 16; i++) {
    char c = s[i];
    value <<= 4;
    if (c >= '0' && c <= '9')
      value |= (uint64_t)(c - '0');
    else if (c >= 'a' && c <= 'f')
      value |= (uint64_t)(c - 'a' + 10);
    else
      return false;
  }
  *out = value;
  return true;
}

static bool
parse_name(const char *name, uint64_t *broker, uint64_t *id) {
  size_t prefix = sizeof(SHARED_PORT_PREFIX) - 1;

  if (strnlen(name, SHARED_PORT_NAME_LENGTH + 1) != SHARED_PORT_NAME_LENGTH)
    return false;
  if (strncmp(name, SHARED_PORT_PREFIX, prefix))
    return false;
  name += prefix;
  return parse_hex16(name, broker) && name[16] == '_' && parse_hex16(name + 17, id);
}

bool
shared_port_publish(mach_port_t port, char *name, size_t name_size) {
  struct shared_port_entry *entries;
  uint64_t id;

  if (name_size < SHARED_PORT_NAME_LENGTH + 1 || !MACH_PORT_VALID(port))
    return false;

  pthread_mutex_lock(&broker_lock);
  if (!broker_start())
    goto fail;
  if (broker_entry_count == broker_entry_capacity) {
    size_t capacity = broker_entry_capacity ? broker_entry_capacity * 2 : 16;
    entries = realloc(broker_entries, capacity * sizeof(*entries));
    if (!entries)
      goto fail;
    broker_entries = entries;
    broker_entry_capacity = capacity;
  }
  if (mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
    goto fail;
  id = broker_next_id++;
  broker_entries[broker_entry_count].id = id;
  broker_entries[broker_entry_count].port = port;
  broker_entry_count++;
  snprintf(name, name_size, SHARED_PORT_PREFIX "%016" PRIx64 "_%016" PRIx64, broker_id, id);
  pthread_mutex_unlock(&broker_lock);
  return true;

fail:
  pthread_mutex_unlock(&broker_lock);
  return false;
}

void
shared_port_revoke(const char *name) {
  struct shared_port_entry *entry;
  uint64_t broker, id;

  if (!parse_name(name, &broker, &id))
    return;

  pthread_mutex_lock(&broker_lock);
  if (MACH_PORT_VALID(broker_port) && broker == broker_id && (entry = find_entry(id))) {
    mach_port_deallocate(mach_task_self(), entry->port);
    *entry = broker_entries[--broker_entry_count];
  }
  pthread_mutex_unlock(&broker_lock);
}

/* A send that fails after the kernel took the request in hands it back with
   the destination's disposition rewritten to MACH_MSG_TYPE_PORT_SEND, and its
   rights belong to this task again. mach_msg_destroy releases the destination
   but not the reply right, which the returned header carries under a new name. */
static void
release_if_returned(kern_return_t kr, mach_msg_header_t *header) {
  mach_msg_bits_t bits = header->msgh_bits;
  mach_msg_type_name_t reply_type = MACH_MSGH_BITS_LOCAL(bits);
  mach_port_t reply = header->msgh_local_port;

  if ((kr & ~(MACH_MSG_MASK | 0xff)) != (MACH_SEND_IN_PROGRESS & ~0xff) ||
      MACH_MSGH_BITS_REMOTE(bits) != MACH_MSG_TYPE_PORT_SEND)
    return;
  mach_msg_destroy(header);
  if ((reply_type == MACH_MSG_TYPE_PORT_SEND || reply_type == MACH_MSG_TYPE_PORT_SEND_ONCE) &&
      MACH_PORT_VALID(reply))
    mach_port_deallocate(mach_task_self(), reply);
}

bool
shared_port_open(const char *name, mach_port_t *port) {
  union {
    struct shared_port_request request;
    struct {
      struct shared_port_reply reply;
      mach_msg_trailer_t trailer;
    } received;
  } msg;
  mach_port_t bp = MACH_PORT_NULL, broker = MACH_PORT_NULL, reply = MACH_PORT_NULL;
  mach_msg_header_t *header = &msg.request.header;
  struct shared_port_reply *answer = &msg.received.reply;
  uint64_t broker_name_id, id;
  name_t service;
  kern_return_t kr;
  bool ret = false;

  *port = MACH_PORT_NULL;
  if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS)
    return false;

  if (!parse_name(name, &broker_name_id, &id)) {
    /* A name registered directly by a DXMT without the broker */
    strlcpy(service, name, sizeof(service));
    kr = bootstrap_look_up(bp, service, port);
    mach_port_deallocate(mach_task_self(), bp);
    if (kr != KERN_SUCCESS) {
      *port = MACH_PORT_NULL;
      return false;
    }
    return true;
  }

  snprintf(service, sizeof(service), SHARED_PORT_PREFIX "%016" PRIx64, broker_name_id);
  kr = bootstrap_look_up(bp, service, &broker);
  mach_port_deallocate(mach_task_self(), bp);
  if (kr != KERN_SUCCESS)
    return false;

  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) != KERN_SUCCESS) {
    mach_port_deallocate(mach_task_self(), broker);
    return false;
  }

  memset(&msg, 0, sizeof(msg));
  header->msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
  header->msgh_size = sizeof(msg.request);
  header->msgh_remote_port = broker;
  header->msgh_local_port = reply;
  header->msgh_id = SHARED_PORT_REQUEST_ID;
  msg.request.id = id;
  kr = mach_msg(header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT, sizeof(msg.request),
                sizeof(msg), reply, SHARED_PORT_TIMEOUT_MS, MACH_PORT_NULL);
  release_if_returned(kr, header);
  mach_port_deallocate(mach_task_self(), broker);

  if (kr == MACH_MSG_SUCCESS) {
    if (header->msgh_id == SHARED_PORT_REPLY_ID && (header->msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
        header->msgh_size == sizeof(*answer) && answer->body.msgh_descriptor_count == 1 &&
        answer->port.type == MACH_MSG_PORT_DESCRIPTOR &&
        answer->port.disposition == MACH_MSG_TYPE_PORT_SEND && MACH_PORT_VALID(answer->port.name)) {
      *port = answer->port.name;
      ret = true;
    } else {
      mach_msg_destroy(header);
    }
  }
  /* A reply that arrives later is destroyed with the port */
  mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1);
  return ret;
}

#define STATUS_SUCCESS 0
#define STATUS_UNSUCCESSFUL 0xC0000001

NTSTATUS
_WMTSharedPortPublish(void *obj) {
  struct unixcall_bootstrap *params = obj;
  return shared_port_publish(params->mach_port, params->name, sizeof(params->name)) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

NTSTATUS
_WMTSharedPortOpen(void *obj) {
  struct unixcall_bootstrap *params = obj;
  params->name[sizeof(params->name) - 1] = '\0';
  return shared_port_open(params->name, &params->mach_port) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

NTSTATUS
_WMTSharedPortRevoke(void *obj) {
  struct unixcall_bootstrap *params = obj;
  params->name[sizeof(params->name) - 1] = '\0';
  shared_port_revoke(params->name);
  return STATUS_SUCCESS;
}

NTSTATUS
_WMTMachPortDeallocate(void *obj) {
  struct unixcall_bootstrap *params = obj;
  if (MACH_PORT_VALID(params->mach_port))
    mach_port_deallocate(mach_task_self(), params->mach_port);
  return STATUS_SUCCESS;
}
