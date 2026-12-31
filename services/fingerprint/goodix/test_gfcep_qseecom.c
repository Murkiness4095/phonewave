/* SPDX-License-Identifier: LGPL-2.1-or-later */
#include <assert.h>
#include <errno.h>
#include <linux/qcom_qseecom.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "gfcep-qseecom.h"

static unsigned calls, sent, envelope_status, app_status;
static int reply_status;
static unsigned reply_offset = 12, reply_length = 152;

static uint32_t word(const void *p, unsigned byte)
{
    uint32_t n;
    memcpy(&n, (const uint8_t *)p + byte, sizeof(n));
    return n;
}

int __wrap_ioctl(int fd, unsigned long cmd, ...)
{
    assert(fd == 42);
    calls++;
    va_list ap;
    va_start(ap, cmd);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    switch (cmd) {
    case 0xc0489706UL: {
        struct qcom_qseecom_lookup *a = arg;
        assert(!strcmp(a->name, "gfcep") && !a->app_id && !a->reserved);
        a->app_id = 123;
        return 0;
    }
    case QCOM_QSEECOM_IOC_LOOKUP: {
        struct qcom_qseecom_lookup *a = arg;
        assert(!strcmp(a->name, "keymaster64") && !a->app_id && !a->reserved);
        a->app_id = 456;
        return 0;
    }
    case QCOM_QSEECOM_IOC_SEND: {
        const struct qcom_qseecom_send *a = arg;
        const void *req = (void *)(uintptr_t)a->req_ptr;
        uint32_t *rsp = (void *)(uintptr_t)a->rsp_ptr;
        assert(a->app_id == 456 && a->req_len == 8 && a->rsp_len == 256);
        assert(word(req, 0) == 0x205 && word(req, 4) == 2);
        rsp[0] = reply_status;
        rsp[1] = reply_offset;
        rsp[2] = reply_length;
        memset(rsp + 3, 0x5a, 152);
        return 0;
    }
    case 0xc0389709UL: {
        const struct qcom_qseecom_send *a = arg;
        const uint8_t *m = arg;
        const void *req = (void *)(uintptr_t)a->req_ptr;
        uint32_t *rsp = (void *)(uintptr_t)a->rsp_ptr;
        uint64_t payload_ptr;
        memcpy(&payload_ptr, m + 32, sizeof(payload_ptr));
        uint32_t *payload = (void *)(uintptr_t)payload_ptr;
        assert(a->app_id == 123 && a->req_len == 64 && a->rsp_len == 64);
        assert(word(m, 44) == 0 && word(m, 48) == 32 && word(m, 52) == 36);
        assert(word(req, 0) == 0 && word(req, 32) == 0 && word(req, 36) == 0);
        assert(word(req, 4) == word(m, 40) && word(req, 8) == ++sent);
        if (payload[1] == 1000) {
            assert(payload[2] == 10 && word(m, 40) == 284);
            assert(payload[7] == 0 && payload[8] == 12 && payload[9] == 152);
            const uint8_t *raw = (const uint8_t *)payload + 40;
            for (unsigned i = 0; i < 152; i++) assert(raw[i] == 0x5a);
            for (unsigned i = 152; i < 244; i++) assert(raw[i] == 0);
        } else {
            assert(payload[1] == 1002 && payload[2] == 9 && word(m, 40) == 28);
        }
        rsp[7] = envelope_status;
        payload[3] = app_status;
        return 0;
    }
    case 0x40089707UL:
        assert(word(arg, 0) == 123 && word(arg, 4) == 0);
        return 0;
    default:
        assert(0 && "unexpected ioctl");
        return -1;
    }
}

int main(void)
{
    struct gfcep_qseecom dev;
    assert(gfcep_qseecom_start(&dev, 42) == 0);
    assert(gfcep_qseecom_provision(&dev) == 0 && sent == 1);
    reply_length = 32;
    assert(gfcep_qseecom_provision(&dev) == -EPROTO && sent == 1);
    reply_length = 152;
    reply_offset = 255;
    assert(gfcep_qseecom_provision(&dev) == -EPROTO && sent == 1);
    reply_offset = 12;
    reply_status = -30;
    assert(gfcep_qseecom_provision(&dev) == -EPROTO && sent == 1);
    uint32_t wake[7] = {0, 1002, 9};
    app_status = 0x3f0;
    assert(gfcep_qseecom_exchange(&dev, wake, sizeof(wake)) == 0x3f0 && sent == 2);
    wake[3] = 0;
    envelope_status = 1;
    assert(gfcep_qseecom_exchange(&dev, wake, sizeof(wake)) == -EIO && sent == 3);
    wake[3] = 0;
    assert(gfcep_qseecom_exchange(&dev, wake, sizeof(wake) - 1) == -EINVAL && sent == 3);
    assert(gfcep_qseecom_stop(&dev) == 0);
    unsigned stopped = calls;
    assert(gfcep_qseecom_exchange(&dev, wake, sizeof(wake)) == -EINVAL && calls == stopped);
    return 0;
}
