/*
 * Zero copy to the Windows host over VAIL: dxgkrnl's way of handing a GPU
 * resource of the guest's to one process on the host, the VM's VAIL process.
 * On the host that is weaselway-vail.exe, a service of the viewer's that the
 * viewer claims the handles from (freerdp's WEASELWAY.md).
 *
 * A dxgdrm frame descriptor is a /dev/dxg resource (anon_inode:dxgresource).
 * It is opened on our own /dev/dxg device once per buffer, and shared with the
 * host once per client: LX_DXSHAREOBJECTWITHHOST puts an NT handle to it into
 * the VAIL process and returns that handle's value.
 */

#ifndef WEASELWAY_VAIL_H
#define WEASELWAY_VAIL_H

#include <stdbool.h>
#include <stdint.h>

struct vail;

/* The opened resource; all 0 for none. */
struct vail_resource {
    uint32_t device;
    uint32_t resource;
};

/* NULL without /dev/dxg. */
struct vail *vail_new(void);
void vail_free(struct vail *vail);

/* Open the resource behind @fd, a dxgdrm frame descriptor. */
bool vail_open(struct vail *vail, int fd, struct vail_resource *res);
/* Share it with the host's VAIL process: the handle there, 0 on failure, for
 * instance because no process is registered for the VM. */
uint64_t vail_share(struct vail *vail, const struct vail_resource *res);
void vail_close(struct vail *vail, struct vail_resource *res);

#endif
