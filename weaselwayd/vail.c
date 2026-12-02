/* See vail.h. */

#define G_LOG_DOMAIN "weaselwayd"

#include "vail.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <glib.h>
#include <linux/types.h>

/*
 * The parts of the WSL kernel's d3dkmthk.h uapi that are used here, which no
 * distribution installs.
 */
struct d3dkmthandle {
    __u32 v;
};

struct winluid {
    __u32 a;
    __u32 b;
};

struct d3dkmt_adapterinfo {
    struct d3dkmthandle adapter_handle;
    struct winluid adapter_luid;
    __u32 num_sources;
    __u32 present_move_regions_preferred;
};

struct d3dkmt_enumadapters3 {
    __u64 filter;
    __u32 adapter_count;
    __u32 reserved;
    __u64 adapters;
};

struct d3dkmt_closeadapter {
    struct d3dkmthandle adapter_handle;
};

struct d3dkmt_createdevice {
    struct d3dkmthandle adapter;
    __u32 reserved3;
    __u32 flags;
    struct d3dkmthandle device;
    __u64 command_buffer;
    __u32 command_buffer_size;
    __u32 reserved;
    __u64 allocation_list;
    __u32 allocation_list_size;
    __u32 reserved1;
    __u64 patch_location_list;
    __u32 patch_location_list_size;
    __u32 reserved2;
};

struct d3dkmt_destroydevice {
    struct d3dkmthandle device;
};

struct d3dkmt_queryresourceinfofromnthandle {
    struct d3dkmthandle device;
    __u32 reserved;
    __u64 nt_handle;
    __u64 private_runtime_data;
    __u32 private_runtime_data_size;
    __u32 total_priv_drv_data_size;
    __u32 resource_priv_drv_data_size;
    __u32 allocation_count;
};

struct d3dddi_openallocationinfo2 {
    struct d3dkmthandle allocation;
    __u64 priv_drv_data;
    __u32 priv_drv_data_size;
    __u64 gpu_va;
    __u64 reserved[6];
};

struct d3dkmt_openresourcefromnthandle {
    struct d3dkmthandle device;
    __u32 reserved;
    __u64 nt_handle;
    __u32 allocation_count;
    __u32 reserved1;
    __u64 open_alloc_info;
    int private_runtime_data_size;
    __u32 reserved2;
    __u64 private_runtime_data;
    __u32 resource_priv_drv_data_size;
    __u32 reserved3;
    __u64 resource_priv_drv_data;
    __u32 total_priv_drv_data_size;
    __u64 total_priv_drv_data;
    struct d3dkmthandle resource;
    struct d3dkmthandle keyed_mutex;
    __u64 keyed_mutex_private_data;
    __u32 keyed_mutex_private_data_size;
    struct d3dkmthandle sync_object;
};

struct d3dkmt_destroyallocation2 {
    struct d3dkmthandle device;
    struct d3dkmthandle resource;
    __u64 allocations;
    __u32 alloc_count;
    __u32 flags;
};

struct d3dkmt_shareobjectwithhost {
    struct d3dkmthandle device_handle;
    struct d3dkmthandle object_handle;
    __u64 reserved;
    __u64 object_vail_nt_handle;
};

#define LX_DXCREATEDEVICE _IOWR(0x47, 0x02, struct d3dkmt_createdevice)
#define LX_DXDESTROYALLOCATION2 _IOWR(0x47, 0x13, struct d3dkmt_destroyallocation2)
#define LX_DXCLOSEADAPTER _IOWR(0x47, 0x15, struct d3dkmt_closeadapter)
#define LX_DXDESTROYDEVICE _IOWR(0x47, 0x19, struct d3dkmt_destroydevice)
#define LX_DXENUMADAPTERS3 _IOWR(0x47, 0x3e, struct d3dkmt_enumadapters3)
#define LX_DXQUERYRESOURCEINFOFROMNTHANDLE \
    _IOWR(0x47, 0x41, struct d3dkmt_queryresourceinfofromnthandle)
#define LX_DXOPENRESOURCEFROMNTHANDLE _IOWR(0x47, 0x42, struct d3dkmt_openresourcefromnthandle)
#define LX_DXSHAREOBJECTWITHHOST _IOWR(0x47, 0x44, struct d3dkmt_shareobjectwithhost)

#define MAX_ADAPTERS 8

struct vail {
    int fd;
    unsigned n_adapters;
    struct d3dkmt_adapterinfo adapters[MAX_ADAPTERS];
    /* A device per adapter, created when first needed; 0 until then. */
    uint32_t devices[MAX_ADAPTERS];
    /* The adapter the last resource opened on, which the next one most
     * likely does too. */
    unsigned last;
};

struct vail *
vail_new(void)
{
    struct vail *vail = g_new0(struct vail, 1);
    struct d3dkmt_enumadapters3 enumerate = {
        .adapter_count = MAX_ADAPTERS,
        .adapters = (uintptr_t)vail->adapters,
    };

    vail->fd = open("/dev/dxg", O_RDWR | O_CLOEXEC);
    if (vail->fd < 0 || ioctl(vail->fd, LX_DXENUMADAPTERS3, &enumerate)) {
        g_message("VAIL: no /dev/dxg adapters: %s", g_strerror(errno));
        vail_free(vail);
        return NULL;
    }
    vail->n_adapters = MIN(enumerate.adapter_count, MAX_ADAPTERS);
    return vail;
}

void
vail_free(struct vail *vail)
{
    if (!vail)
        return;
    for (unsigned i = 0; i < vail->n_adapters; i++) {
        struct d3dkmt_destroydevice destroy = { .device = { vail->devices[i] } };
        struct d3dkmt_closeadapter close_adapter = { vail->adapters[i].adapter_handle };

        if (vail->devices[i])
            (void)ioctl(vail->fd, LX_DXDESTROYDEVICE, &destroy);
        (void)ioctl(vail->fd, LX_DXCLOSEADAPTER, &close_adapter);
    }
    if (vail->fd >= 0)
        close(vail->fd);
    g_free(vail);
}

static uint32_t
device(struct vail *vail, unsigned adapter)
{
    struct d3dkmt_createdevice create = { .adapter = vail->adapters[adapter].adapter_handle };

    if (!vail->devices[adapter] && ioctl(vail->fd, LX_DXCREATEDEVICE, &create) == 0)
        vail->devices[adapter] = create.device.v;
    return vail->devices[adapter];
}

/* EINVAL from an adapter the resource is not on. */
static bool
open_on(struct vail *vail, unsigned adapter, int fd, struct vail_resource *res)
{
    struct d3dkmt_queryresourceinfofromnthandle query = { .device = { device(vail, adapter) },
                                                          .nt_handle = (__u64)fd };
    struct d3dkmt_openresourcefromnthandle open_res = { 0 };
    void *runtime, *resource_data, *total;
    struct d3dddi_openallocationinfo2 *allocations;
    bool ok;

    if (!query.device.v || ioctl(vail->fd, LX_DXQUERYRESOURCEINFOFROMNTHANDLE, &query))
        return false;

    /* Filled in by the kernel and not needed afterwards. */
    runtime = g_malloc0(MAX(query.private_runtime_data_size, 1));
    resource_data = g_malloc0(MAX(query.resource_priv_drv_data_size, 1));
    total = g_malloc0(MAX(query.total_priv_drv_data_size, 1));
    allocations = g_new0(struct d3dddi_openallocationinfo2, MAX(query.allocation_count, 1));
    open_res = (struct d3dkmt_openresourcefromnthandle){
        .device = query.device,
        .nt_handle = (__u64)fd,
        .allocation_count = query.allocation_count,
        .open_alloc_info = (uintptr_t)allocations,
        .private_runtime_data_size = (int)query.private_runtime_data_size,
        .private_runtime_data = (uintptr_t)runtime,
        .resource_priv_drv_data_size = query.resource_priv_drv_data_size,
        .resource_priv_drv_data = (uintptr_t)resource_data,
        .total_priv_drv_data_size = query.total_priv_drv_data_size,
        .total_priv_drv_data = (uintptr_t)total,
    };
    ok = ioctl(vail->fd, LX_DXOPENRESOURCEFROMNTHANDLE, &open_res) == 0;
    g_free(runtime);
    g_free(resource_data);
    g_free(total);
    g_free(allocations);
    if (!ok)
        return false;

    res->device = query.device.v;
    res->resource = open_res.resource.v;
    return true;
}

bool
vail_open(struct vail *vail, int fd, struct vail_resource *res)
{
    *res = (struct vail_resource){ 0 };
    if (vail->n_adapters == 0)
        return false;
    for (unsigned n = 0; n < vail->n_adapters; n++) {
        unsigned adapter = (vail->last + n) % vail->n_adapters;

        if (open_on(vail, adapter, fd, res)) {
            vail->last = adapter;
            return true;
        }
    }
    g_warning("VAIL: cannot open buffer fd %d on any adapter", fd);
    return false;
}

uint64_t
vail_share(struct vail *vail, const struct vail_resource *res)
{
    struct d3dkmt_shareobjectwithhost share = {
        .device_handle = { res->device },
        .object_handle = { res->resource },
    };

    if (ioctl(vail->fd, LX_DXSHAREOBJECTWITHHOST, &share)) {
        g_warning("VAIL: LX_DXSHAREOBJECTWITHHOST failed: %s", g_strerror(errno));
        return 0;
    }
    return share.object_vail_nt_handle;
}

void
vail_close(struct vail *vail, struct vail_resource *res)
{
    struct d3dkmt_destroyallocation2 destroy = {
        .device = { res->device },
        .resource = { res->resource },
    };

    if (res->resource && ioctl(vail->fd, LX_DXDESTROYALLOCATION2, &destroy))
        g_warning("VAIL: LX_DXDESTROYALLOCATION2 failed: %s", g_strerror(errno));
    *res = (struct vail_resource){ 0 };
}
