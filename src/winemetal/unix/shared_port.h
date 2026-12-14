#ifndef WINEMETAL_SHARED_PORT_H
#define WINEMETAL_SHARED_PORT_H

#include <mach/mach.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * Hands the Mach ports of shared resources to other processes.
 *
 * The bootstrap server keeps a send right to every port registered with it
 * and has no call to remove a registration; it drops one only when the port
 * dies. A shared texture or event port never dies while a send right to it
 * exists, so registering it directly would keep the resource alive until
 * logout. Instead each process registers one broker port whose receive right
 * it owns, under "DXMT_shared_v2_<broker>", and answers requests for the
 * resources it published. The name goes away when the process exits.
 *
 * A resource is named "DXMT_shared_v2_<broker>_<id>", <broker> and <id>
 * as 16 lowercase hex digits each.
 *
 * Request: a simple message, msgh_id SHARED_PORT_REQUEST_ID, the reply port as
 * a send-once right in msgh_local_port, body one uint64_t: the resource id.
 * Reply: a complex message to that send-once right, msgh_id
 * SHARED_PORT_REPLY_ID, one port descriptor with a copied send right to the
 * resource's port, or MACH_PORT_NULL when the id is not published.
 */

#define SHARED_PORT_PREFIX "DXMT_shared_v2_"
/* Length of a resource name without the terminating NUL */
#define SHARED_PORT_NAME_LENGTH (sizeof(SHARED_PORT_PREFIX) - 1 + 16 + 1 + 16)
#define SHARED_PORT_REQUEST_ID 0x44584d01
#define SHARED_PORT_REPLY_ID 0x44584d02

/* Publishes a send right to `port` (the caller keeps its own) and writes the
   resource name to `name`, which holds at least SHARED_PORT_NAME_LENGTH + 1
   bytes. */
bool shared_port_publish(mach_port_t port, char *name, size_t name_size);

/* Withdraws a resource this process published: later opens fail. */
void shared_port_revoke(const char *name);

/* Asks the publishing process for a send right to the resource `name`. A
   name of another form is looked up directly, as a DXMT without the broker
   registered it. The caller owns the returned right. */
bool shared_port_open(const char *name, mach_port_t *port);

typedef int NTSTATUS;
NTSTATUS _WMTSharedPortPublish(void *obj);
NTSTATUS _WMTSharedPortOpen(void *obj);
NTSTATUS _WMTSharedPortRevoke(void *obj);
NTSTATUS _WMTMachPortDeallocate(void *obj);

#endif
