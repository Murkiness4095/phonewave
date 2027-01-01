/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Cepheus Goodix (gfcep) whole-file requests on QSEE's GPFS listener (0x7000).
 *
 * The app probes /data/vendor/goodix/... through the FS listener (0x0a,
 * gfcep-files.h) and writes/reads those files with legacy GPFS commands 0..3
 * (read, write, remove, rename). qseecom-secure-storage owns 0x7000, so it
 * routes only paths accepted by storage_name() here, confined to the same
 * private Cepheus store and read-only calibration directory as gfcep-files.h.
 */
#ifndef GFCEP_GPFS_H
#define GFCEP_GPFS_H

#include <stdlib.h>
#include "goodix-files.h"
#include "gpfs_msg.h"

#define GFCEP_STORE_DIR "/var/lib/phonewave-fingerprint/cepheus"
#define GFCEP_CALIBRATION_DIR "/var/lib/phonewave-fingerprint/calibration"

/* Whether a request belongs to the Cepheus Goodix app. Every layout has the
 * primary path at offset 4. */
static bool gfcep_gp_request(const void *memory)
{
    uint32_t cmd;
    struct goodix_files probe = { .cepheus = true };
    char name[80];

    memcpy(&cmd, memory, sizeof(cmd));
    return cmd <= 3 && storage_name(&probe, (const char *)memory + 4, name) >= 0;
}

static int gfcep_gp_backup(struct goodix_files *s, int source, const char *path)
{
    char name[80];
    if (storage_name(s, path, name) != 1) { errno = EROFS; return -1; }
    if (strstr(name, ".bak.bak")) { errno = EINVAL; return -1; }
    char backup[TZ_CM_MAX_NAME_LEN];
    int length = snprintf(backup, sizeof(backup), "%s.bak", path);
    if (length < 0 || length >= (int)sizeof(backup)) { errno = ENAMETOOLONG; return -1; }
    int target = storage_openat(s, backup, O_RDWR | O_CREAT);
    if (target < 0) return -1;
    uint8_t buffer[4096];
    off_t offset = 0;
    int ret = 0;
    for (;;) {
        ssize_t count = pread(source, buffer, sizeof(buffer), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { ret = -1; break; }
        if (!count) break;
        ssize_t written = 0;
        while (written < count) {
            ssize_t n = pwrite(target, buffer + written, count - written, offset + written);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ret = -1; break; }
            written += n;
        }
        if (ret) break;
        offset += count;
    }
    explicit_bzero(buffer, sizeof(buffer));
    if (!ret && (ftruncate(target, offset) || fsync(target) || fsync(s->store))) ret = -1;
    int saved = errno;
    close(target);
    errno = saved;
    return ret;
}

/* Serves one legacy GPFS request (cmd 0..3) in place. Returns the positive
 * errno reported to the TA, or 0 on success. */
static int gfcep_gp_serve(struct goodix_files *s, void *memory, size_t size, uint32_t *moved)
{
    *moved = 0;
    if (size < sizeof(tz_gpfile_write_req_t) || size < sizeof(tz_gpfile_read_rsp_t))
        return EINVAL;
    uint8_t *b = memory;
    uint32_t cmd;
    memcpy(&cmd, b, sizeof(cmd));
    if (cmd > 3) return ENOSYS;

    uint8_t *req = malloc(size);
    if (!req) return ENOMEM;
    memcpy(req, b, size);
    memset(b, 0, size);
    memcpy(b, &cmd, sizeof(cmd));

    const tz_gpfile_read_req_t *r = (void *)req;
    int fd = -1, error = 0;
    storage_log(0x7000u, cmd, r->pathname);

    if (cmd == 0 || cmd == 1) {
        size_t header = cmd ? offsetof(tz_gpfile_write_req_t, buf) : offsetof(tz_gpfile_read_rsp_t, buf);
        size_t cap = size > header ? size - header : 0;
        if (r->offset < 0 || r->count > cap || (uint64_t)r->offset + r->count > GOODIX_STORE_LIMIT) {
            error = EINVAL;
            goto done;
        }
        fd = storage_openat(s, r->pathname, cmd ? (O_RDWR | O_CREAT) : O_RDONLY);
        if (fd < 0) {
            error = errno ? errno : EIO;
            goto done;
        }
        if (cmd == 1) {
            const tz_gpfile_write_req_t *w = (void *)req;
            if (w->backup && gfcep_gp_backup(s, fd, r->pathname)) {
                error = errno ? errno : EIO;
                goto done;
            }
            if (!r->offset && ftruncate(fd, 0)) {
                error = errno ? errno : EIO;
                goto done;
            }
            while (*moved < r->count) {
                ssize_t n = pwrite(fd, w->buf + *moved, r->count - *moved, (off_t)r->offset + *moved);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { error = n ? errno : EIO; goto done; }
                *moved += (uint32_t)n;
            }
            if (fsync(fd) || fsync(s->store)) {
                error = errno ? errno : EIO;
                goto done;
            }
            ((tz_gpfile_write_rsp_t *)b)->num_bytes_written = *moved;
        } else {
            tz_gpfile_read_rsp_t *o = (void *)b;
            while (*moved < r->count) {
                ssize_t n = pread(fd, o->buf + *moved, r->count - *moved, (off_t)r->offset + *moved);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0) { error = errno ? errno : EIO; goto done; }
                if (!n) break;
                *moved += (uint32_t)n;
            }
            o->num_bytes_read = *moved;
        }
    } else if (cmd == 2) {
        if (storage_unlink(s, r->pathname)) error = errno ? errno : EIO;
    } else {
        const tz_gpfile_rename_req_t *rn = (void *)req;
        if (storage_rename(s, rn->from, rn->to)) error = errno ? errno : EIO;
    }

done:
    if (fd >= 0) close(fd);
    if (error) {
        *moved = 0;
        memset(b, 0, size);
        memcpy(b, &cmd, sizeof(cmd));
    }
    ((tz_gpfile_err_rsp_t *)b)->err = error;
    explicit_bzero(req, size);
    free(req);
    return error;
}

#endif
