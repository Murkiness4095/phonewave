/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef GFCEP_QSEECOM_H
#define GFCEP_QSEECOM_H

#include <stddef.h>
#include <stdint.h>

struct gfcep_qseecom {
    int fd;
    uint32_t app_id;
    uint32_t ordinal;
};

/* The caller holds fd open until stop; the kernel ties the app to that fd. */
int gfcep_qseecom_start(struct gfcep_qseecom *, int fd);
int gfcep_qseecom_stop(struct gfcep_qseecom *);
int gfcep_qseecom_provision(struct gfcep_qseecom *);
/* Negative values are errors; positive values are command status from gfcep. */
int gfcep_qseecom_exchange(struct gfcep_qseecom *, uint32_t *packet, size_t size);

#endif
