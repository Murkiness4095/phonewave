/* SPDX-License-Identifier: LGPL-2.1-or-later */
#define _GNU_SOURCE
#include "gfcep-qseecom.h"

#include <errno.h>
#include <linux/qcom_qseecom.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

/* Cepheus starts a named firmware image; Phonewave's generic LOAD takes bytes. */
struct gfcep_stop_request {
    uint32_t app_id;
    uint32_t reserved;
};

struct gfcep_send_request {
    struct qcom_qseecom_send send;
    uint64_t payload_ptr;
    uint32_t payload_len;
    uint32_t patch_offsets[3];
};

#define GFCEP_APP_START _IOWR(QCOM_QSEECOM_IOC_MAGIC, 6, struct qcom_qseecom_lookup)
#define GFCEP_APP_STOP _IOW(QCOM_QSEECOM_IOC_MAGIC, 7, struct gfcep_stop_request)
#define GFCEP_SEND _IOWR(QCOM_QSEECOM_IOC_MAGIC, 9, struct gfcep_send_request)

struct gfcep_envelope {
    uint32_t workspace;
    uint32_t size;
    uint32_t ordinal;
    uint32_t reserved;
    uint64_t local_milliseconds;
    uint32_t tail[10];
};

_Static_assert(sizeof(struct gfcep_envelope) == 64, "gfcep envelope size");

int gfcep_qseecom_start(struct gfcep_qseecom *d, int fd)
{
    struct qcom_qseecom_lookup start = { .name = "gfcep" };
    *d = (struct gfcep_qseecom){ .fd = fd };
    if (ioctl(fd, GFCEP_APP_START, &start) < 0)
        return -errno;
    if (!start.app_id)
        return -EPROTO;
    d->app_id = start.app_id;
    return 0;
}

int gfcep_qseecom_stop(struct gfcep_qseecom *d)
{
    if (!d->app_id)
        return 0;
    struct gfcep_stop_request stop = { .app_id = d->app_id };
    if (ioctl(d->fd, GFCEP_APP_STOP, &stop) < 0)
        return -errno;
    d->app_id = 0;
    return 0;
}

int gfcep_qseecom_exchange(struct gfcep_qseecom *d, uint32_t *packet, size_t size)
{
    if (!d->app_id || size < 28 || size > UINT16_MAX || size % sizeof(*packet) ||
        packet[0] || packet[3])
        return -EINVAL;

    struct timespec now;
    struct tm local;
    if (clock_gettime(CLOCK_REALTIME, &now) || !localtime_r(&now.tv_sec, &local))
        return -errno;
    struct gfcep_envelope request = {
        .size = (uint32_t)size,
        .ordinal = ++d->ordinal,
        .local_milliseconds = (local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec) *
                              1000ULL + now.tv_nsec / 1000000,
    };
    uint32_t response[16] = {0};
    struct gfcep_send_request args = {
        .send = {
            .app_id = d->app_id,
            .req_len = sizeof(request),
            .rsp_len = sizeof(response),
            .req_ptr = (uintptr_t)&request,
            .rsp_ptr = (uintptr_t)response,
        },
        .payload_ptr = (uintptr_t)packet,
        .payload_len = (uint32_t)size,
        .patch_offsets = {0, 32, 36},
    };
    if (ioctl(d->fd, GFCEP_SEND, &args) < 0)
        return -errno;
    return response[7] ? -EIO : (int32_t)packet[3];
}

int gfcep_qseecom_provision(struct gfcep_qseecom *d)
{
    if (!d->app_id)
        return -EINVAL;
    struct qcom_qseecom_lookup km = { .name = "keymaster64" };
    if (ioctl(d->fd, QCOM_QSEECOM_IOC_LOOKUP, &km) < 0)
        return -errno;
    if (!km.app_id)
        return -EPROTO;

    uint32_t request[] = {0x205, 2};
    uint32_t packet[7 + 256 / sizeof(uint32_t)] = {0, 1000, 10};
    uint32_t *reply = packet + 7;
    struct qcom_qseecom_send args = {
        .app_id = km.app_id,
        .req_len = sizeof(request),
        .rsp_len = 256,
        .req_ptr = (uintptr_t)request,
        .rsp_ptr = (uintptr_t)reply,
    };
    int ret;
    if (ioctl(d->fd, QCOM_QSEECOM_IOC_SEND, &args) < 0)
        ret = -errno;
    else if (reply[0] || reply[1] != 12 || reply[2] != 152)
        ret = -EPROTO;
    else
        ret = gfcep_qseecom_exchange(d, packet, sizeof(packet));
    explicit_bzero(packet, sizeof(packet));
    return ret;
}
