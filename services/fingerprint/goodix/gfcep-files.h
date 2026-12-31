/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef GFCEP_FILES_H
#define GFCEP_FILES_H

#include <linux/qcom_qseecom.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include "goodix-files.h"

#define GFCEP_QSEECOM_NODE "/dev/qseecom_app"
enum { GFCEP_FS_WRITTEN=1, GFCEP_FS_FAILED=2, GFCEP_FS_PENDING=4 };

struct gfcep_files {
    struct goodix_files files;
    atomic_uint effects;
    atomic_int error;
    int fd;
    pthread_t listener;
    bool started;
};

static void *gfcep_files_listen(void *opaque)
{
    struct gfcep_files *s=opaque;
    unsigned char frame[FILE_SERVICE_BUF_LEN];
    struct qcom_qseecom_listener_buf io={.buf_ptr=(uintptr_t)frame,.buf_size=sizeof(frame)};
    for (;;) {
        /* LISTENER_WAIT blocks in an interruptible ioctl, not a POSIX cancellation point. */
        pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS,NULL);
        int ret=ioctl(s->fd,QCOM_QSEECOM_IOC_LISTENER_WAIT,&io);
        pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED,NULL);
        if (ret<0) {
            if (errno==EINTR || errno==EAGAIN) continue;
            break;
        }
        struct goodix_fs_effect effect={0};
        io.status=storage_fs(&s->files,frame,sizeof(frame),&effect);
        unsigned flags=(effect.write?GFCEP_FS_WRITTEN:0) | (effect.failed?GFCEP_FS_FAILED:0) |
                       (effect.pending?GFCEP_FS_PENDING:0);
        if (!effect.pending) atomic_fetch_and(&s->effects,~(unsigned)GFCEP_FS_PENDING);
        atomic_fetch_or(&s->effects,flags);
        ret=ioctl(s->fd,QCOM_QSEECOM_IOC_LISTENER_REPLY,&io);
        int error=errno;
        explicit_bzero(frame,sizeof(frame));
        if (ret<0) {errno=error;break;}
    }
    atomic_store(&s->error,-errno);
    return NULL;
}

static void gfcep_files_stop(struct gfcep_files *s)
{
    if (s->started) {
        pthread_cancel(s->listener);
        pthread_join(s->listener,NULL);
        s->started=false;
    }
    if (s->fd>=0) {close(s->fd);s->fd=-1;}
    for (size_t i=0;i<sizeof(s->files.files)/sizeof(*s->files.files);i++)
        if (s->files.files[i]>=0) {close(s->files.files[i]);s->files.files[i]=-1;}
    if (s->files.calibration>=0) {close(s->files.calibration);s->files.calibration=-1;}
    if (s->files.store>=0) {close(s->files.store);s->files.store=-1;}
}

static int gfcep_open_qseecom(void)
{
    int fd=open(GFCEP_QSEECOM_NODE,O_RDWR|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0) return -errno;
    struct stat st;
    if (fstat(fd,&st) || !S_ISCHR(st.st_mode) || st.st_uid || (st.st_mode&077)) {
        close(fd);
        return -EACCES;
    }
    return fd;
}

static int gfcep_files_start(struct gfcep_files *s)
{
    s->files.cepheus=true;
    s->files.store=storage_open_dir("/var/lib/phonewave-fingerprint/cepheus",1);
    if (s->files.store<0) return -errno;
    s->files.calibration=storage_open_dir("/var/lib/phonewave-fingerprint/calibration",0);
    if (s->files.calibration<0 && errno!=ENOENT) return -errno;
    if (s->files.calibration>=0) {
        struct stat calibration,store;
        if (fstat(s->files.calibration,&calibration) || fstat(s->files.store,&store)) return -errno;
        if (calibration.st_dev==store.st_dev && calibration.st_ino==store.st_ino) return -EINVAL;
    }
    s->fd=gfcep_open_qseecom();
    if (s->fd<0) return s->fd;
    struct qcom_qseecom_listener_reg reg={.listener_id=FILE_SERVICE_ID,.buf_size=FILE_SERVICE_BUF_LEN};
    if (ioctl(s->fd,QCOM_QSEECOM_IOC_REGISTER_LISTENER,&reg)<0) return -errno;
    int err=pthread_create(&s->listener,NULL,gfcep_files_listen,s);
    if (err) return -err;
    s->started=true;
    return 0;
}

static void gfcep_files_begin_mutation(struct gfcep_files *s)
{
    atomic_fetch_and(&s->effects,GFCEP_FS_PENDING);
}

static int gfcep_files_end_mutation(struct gfcep_files *s)
{
    return atomic_load(&s->effects)==GFCEP_FS_WRITTEN?0:-EIO;
}

#endif
