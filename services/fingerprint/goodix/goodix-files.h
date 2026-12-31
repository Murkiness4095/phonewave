/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef GOODIX_FILES_H
#define GOODIX_FILES_H

#include <stdbool.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#undef MSGV
#undef MSGD
#include "fs_msg.h"

#define GOODIX_TEMPLATE_ROOT "/data/vendor/goodix/"
/* Factory calibration the trusted apps read from persist's goodix/, served
 * read-only from the calibration copy. One list for every Goodix family, as
 * secure storage serves them all: the NX809J's ultrasonic app, then the
 * optical "SZ" app of the Edge 40 Pro (rtwo), which also reads the base and
 * matrix files through legacy GPFS. A phone's copy holds only its own. */
#define GOODIX_CALIBRATION_NAMES \
    "cali_data_0.so","cali_data_0.so.bak","cali_data_extra_0.so.bak", \
    "cali_data.so","cali_data.so.bak","BMatrix.so","HLBMatrix.so","ExtraBMatrix.so", \
    "caliParamsInfo.so","chartbase.so","midbase.so","midbase.so.bak", \
    "highflesh.so","highflesh.so.bak","extra_cali_data.so","extra_cali_data.so.bak", \
    "gf_extra_feature.so","gf_cali_uid.so"
#define GOODIX_STORE_LIMIT (4*1024*1024)
#define GOODIX_STORE_FILES 64

struct goodix_files {
    int calibration,store,files[8],last_errno;
    bool sync_on_close[8];
    bool cepheus;
};

struct goodix_fs_effect {
    bool write, failed, pending;
};

static int storage_open_dir(const char *path,int create)
{
    if (create && mkdir(path,0700) && errno!=EEXIST) return -1;
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    struct stat st;
    if (fd>=0 && create && (fstat(fd,&st) || st.st_uid!=0 || (st.st_mode&077))) {close(fd);errno=EACCES;return -1;}
    return fd;
}

/* Which directory a TA path names: 0 calibration (read-only), 1 private
 * store, -1 denied. The basename is copied to name. */
static int storage_name(const struct goodix_files *s,const char *path,char name[80])
{
    static const char *calibration[]={GOODIX_CALIBRATION_NAMES};
    static const char *persist[]={"/mnt/vendor/persist/goodix/","/persist/goodix/"};
    if (!memchr(path,0,TZ_CM_MAX_NAME_LEN)) {errno=EINVAL;return -1;}
    for (size_t j=0;j<sizeof(persist)/sizeof(*persist);j++) {
        size_t n=strlen(persist[j]);
        if (strncmp(path,persist[j],n)) continue;
        for (size_t i=0;i<sizeof(calibration)/sizeof(*calibration);i++)
            if (!strcmp(path+n,calibration[i])) {snprintf(name,80,"%s",calibration[i]);return 0;}
    }
    size_t n=strlen(GOODIX_TEMPLATE_ROOT);
    if (strncmp(path,GOODIX_TEMPLATE_ROOT,n)) {errno=EACCES;return -1;}
    const char *base=path+n;
    const char *prefix="";
    if (s->cepheus) {
        if (!strcmp(base,"cepheus")) {errno=EISDIR;return -1;}
        prefix="p-";
        if (!strncmp(base,"cepheus/",8)) {base+=8;prefix="g-";}
    }
    size_t len=strlen(base);
    if (!len || len>=64 || base[0]=='.') {errno=EACCES;return -1;}
    for (size_t i=0;i<len;i++) {
        char c=base[i];
        if (!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='.'||c=='_'||c=='-')) {errno=EACCES;return -1;}
    }
    snprintf(name,80,"%s%s",prefix,base);return 1;
}
static void storage_log(uint32_t id,uint32_t cmd,const char *path)
{
    fprintf(stderr,"storage listener=%#x command=%#x path=\"",id,cmd);
    for (size_t i=0;i<TZ_CM_MAX_NAME_LEN && path[i];i++) {
        unsigned char c=path[i];
        if (c>=32 && c<127 && c!='"' && c!='\\') fputc(c,stderr);
        else fprintf(stderr,"\\x%02x",c);
    }
    fputs("\"\n",stderr);
}
static int storage_check(int fd,struct stat *st)
{
    if (fstat(fd,st)) return -1;
    if (!S_ISREG(st->st_mode) || st->st_size<0 || st->st_size>GOODIX_STORE_LIMIT) {errno=EACCES;return -1;}
    return 0;
}
static int storage_count(struct goodix_files *s)
{
    int scan=openat(s->store,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    if (scan<0) return -1;
    DIR *dir=fdopendir(scan);
    if (!dir) {close(scan);return -1;}
    int count=0;struct dirent *e;
    while ((e=readdir(dir))) if (e->d_name[0]!='.') count++;
    closedir(dir);return count;
}
/* Opens a mapped name. Calibration never opens for writing; a new private
 * file is created only within the file-count bound. */
static int storage_openat(struct goodix_files *s,const char *path,int flags)
{
    char name[80];int where=storage_name(s,path,name);
    if (where<0) return -1;
    int writing=(flags&O_ACCMODE)!=O_RDONLY || (flags&(O_CREAT|O_TRUNC));
    if (!where && writing) {errno=EROFS;return -1;}
    int dir=where?s->store:s->calibration;
    if (dir<0) {errno=ENOENT;return -1;}
    int fd=openat(dir,name,(flags&~(O_TRUNC|O_CREAT|O_EXCL))|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd>=0 && (flags&(O_CREAT|O_EXCL))==(O_CREAT|O_EXCL)) {close(fd);errno=EEXIST;return -1;}
    if (fd<0 && errno==ENOENT && where && (flags&O_CREAT)) {
        int count=storage_count(s);
        if (count<0) return -1;
        if (count>=GOODIX_STORE_FILES) {errno=ENOSPC;return -1;}
        fd=openat(dir,name,(flags&(O_ACCMODE|O_APPEND))|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    }
    if (fd<0) return -1;
    struct stat st;
    if (storage_check(fd,&st)) {int e=errno;close(fd);errno=e;return -1;}
    if (where && st.st_nlink!=1) {close(fd);errno=EACCES;return -1;}
    if ((flags&O_TRUNC) && ftruncate(fd,0)) {int e=errno;close(fd);errno=e;return -1;}
    return fd;
}
static int storage_fd(struct goodix_files *s,int handle)
{
    if (handle<100 || handle>=108 || s->files[handle-100]<0) {errno=EBADF;return -1;}
    return s->files[handle-100];
}
static void storage_stat(tz_stat_t *o,const struct stat *st)
{
    memset(o,0,sizeof(*o));o->st_mode=st->st_mode;o->st_nlink=1;
    o->st_size=st->st_size;o->st_blksize=st->st_blksize;o->st_blocks=st->st_blocks;
}
/* Private-store removal and rename; calibration is never changed. */
static int storage_unlink(struct goodix_files *s,const char *path)
{
    char name[80];int where=storage_name(s,path,name);
    if (where<0) return -1;
    if (!where) {errno=EROFS;return -1;}
    if (unlinkat(s->store,name,0)) return -1;
    return fsync(s->store);
}
static int storage_rename(struct goodix_files *s,const char *from,const char *to)
{
    char a[80],b[80];int wa=storage_name(s,from,a),wb=storage_name(s,to,b);
    if (wa<0 || wb<0) return -1;
    if (!wa || !wb) {errno=EROFS;return -1;}
    if (renameat(s->store,a,s->store,b)) return -1;
    return fsync(s->store);
}
static int storage_fs(struct goodix_files *s,void *mem,size_t size,struct goodix_fs_effect *effect)
{
    unsigned char req[FILE_SERVICE_BUF_LEN];
    if (size<sizeof(req)) return -EINVAL;
    memcpy(req,mem,sizeof(req));
    uint32_t cmd;memcpy(&cmd,req,4);memset(mem,0,size);memcpy(mem,&cmd,4);
    int ret=-1;size_t result_offset=4;errno=EACCES;
    bool mutating=false,changed=false;
    switch (cmd) {
    case TZ_FS_MSG_CMD_FILE_OPEN: {
        const tz_file_open_req_t *r=(void *)req;
        storage_log(FILE_SERVICE_ID,cmd,r->pathname);
        if (r->flags&~(O_ACCMODE|O_CREAT|O_TRUNC|O_APPEND|O_EXCL) || (r->flags&O_ACCMODE)==O_ACCMODE) {errno=EINVAL;break;}
        mutating=(r->flags&O_ACCMODE)!=O_RDONLY || (r->flags&(O_CREAT|O_TRUNC));
        int slot=0;while (slot<8 && s->files[slot]>=0) slot++;
        if (slot==8) {errno=EMFILE;break;}
        int fd=storage_openat(s,r->pathname,r->flags);
        if (fd>=0) {
            s->files[slot]=fd;
            s->sync_on_close[slot]=(r->flags&O_ACCMODE)!=O_RDONLY || (s->cepheus && (r->flags&O_CREAT));
            ret=slot+100;
        }
        break;
    }
    case TZ_FS_MSG_CMD_FILE_CLOSE: {
        const tz_file_close_req_t *r=(void *)req;int fd=storage_fd(s,r->fd);
        if (fd<0) break;
        ret=0;
        mutating=s->sync_on_close[r->fd-100];
        if (mutating && (fsync(fd) || (s->cepheus && fsync(s->store)))) ret=-1;
        int e=errno;
        if (close(fd) && !ret) {ret=-1;e=errno;}
        s->files[r->fd-100]=-1;errno=e;break;
    }
    case TZ_FS_MSG_CMD_FILE_LSEEK: {
        const tz_file_lseek_req_t *r=(void *)req;int fd=storage_fd(s,r->fildes);
        if (fd<0) break;
        if (r->whence!=SEEK_SET && r->whence!=SEEK_CUR && r->whence!=SEEK_END) {errno=EINVAL;break;}
        off_t pos=lseek(fd,r->offset,r->whence);
        if (pos<0) break;
        if (pos>GOODIX_STORE_LIMIT) {errno=EINVAL;break;}
        ret=(int)pos;break;
    }
    case TZ_FS_MSG_CMD_FILE_READ: {
        const tz_file_read_req_t *r=(void *)req;tz_file_read_rsp_t *o=mem;
        result_offset=offsetof(tz_file_read_rsp_t,ret);int fd=storage_fd(s,r->fd);
        if (fd<0) break;
        if (r->count>sizeof(o->buf)) {errno=EINVAL;break;}
        do {ret=read(fd,o->buf,r->count);} while (ret<0 && errno==EINTR);
        break;
    }
    case TZ_FS_MSG_CMD_FILE_WRITE: {
        const tz_file_write_req_t *r=(void *)req;int fd=storage_fd(s,r->fd);
        mutating=true;
        if (fd<0) break;
        int flags=fcntl(fd,F_GETFL);
        if (flags<0) break;
        if ((flags&O_ACCMODE)==O_RDONLY) {errno=EBADF;break;}
        off_t pos;
        if (flags&O_APPEND) {
            struct stat st;
            if (storage_check(fd,&st)) break;
            pos=st.st_size;
        } else {
            pos=lseek(fd,0,SEEK_CUR);
            if (pos<0) break;
        }
        if (r->count>sizeof(r->buf) || pos+(off_t)r->count>GOODIX_STORE_LIMIT) {errno=EFBIG;break;}
        do {ret=write(fd,r->buf,r->count);} while (ret<0 && errno==EINTR);
        if (effect && ret>=0 && (uint32_t)ret!=r->count) {errno=EIO;ret=-1;}
        changed=ret>0;
        break;
    }
    case TZ_FS_MSG_CMD_FILE_SYNC: {
        const tz_file_sync_req_t *r=(void *)req;int fd=storage_fd(s,r->fd);
        mutating=true;
        if (fd>=0) ret=fsync(fd);
        break;
    }
    case TZ_FS_MSG_CMD_FILE_FSTAT: {
        const tz_file_fstat_req_t *r=(void *)req;tz_file_fstat_rsp_t *o=mem;
        result_offset=offsetof(tz_file_fstat_rsp_t,ret);int fd=storage_fd(s,r->filedes);struct stat st;
        if (fd>=0 && !(ret=storage_check(fd,&st))) storage_stat(&o->buf,&st);
        break;
    }
    case TZ_FS_MSG_CMD_FILE_LSTAT: {
        const tz_file_lstat_req_t *r=(void *)req;tz_file_lstat_rsp_t *o=mem;
        result_offset=offsetof(tz_file_lstat_rsp_t,ret);storage_log(FILE_SERVICE_ID,cmd,r->path);
        int fd=storage_openat(s,r->path,O_RDONLY);struct stat st;
        if (fd>=0) {ret=storage_check(fd,&st);if (!ret) storage_stat(&o->buf,&st);int e=errno;close(fd);errno=e;}
        break;
    }
    case TZ_FS_MSG_CMD_FILE_REMOVE:
    case TZ_FS_MSG_CMD_FILE_UNLINK: {
        const tz_file_unlink_req_t *r=(void *)req;
        storage_log(FILE_SERVICE_ID,cmd,r->pathname);ret=storage_unlink(s,r->pathname);
        mutating=ret==0 || errno!=ENOENT;changed=ret==0;break;
    }
    case TZ_FS_MSG_CMD_FILE_RENAME: {
        const tz_file_rename_req_t *r=(void *)req;
        storage_log(FILE_SERVICE_ID,cmd,r->oldfilename);ret=storage_rename(s,r->oldfilename,r->newfilename);
        mutating=true;changed=ret==0;break;
    }
    case TZ_FS_MSG_CMD_FILE_MKDIR: {
        /* Only the template root itself exists; it is the private store. */
        const tz_file_mkdir_req_t *r=(void *)req;storage_log(FILE_SERVICE_ID,cmd,r->pathname);
        size_t n=strlen(GOODIX_TEMPLATE_ROOT);
        if (!strncmp(r->pathname,GOODIX_TEMPLATE_ROOT,n-1) && (!r->pathname[n-1] || (r->pathname[n-1]=='/' && !r->pathname[n]))) ret=0;
        else if (s->cepheus && (!strcmp(r->pathname,GOODIX_TEMPLATE_ROOT "cepheus") ||
                                !strcmp(r->pathname,GOODIX_TEMPLATE_ROOT "cepheus/"))) ret=0;
        else errno=EACCES;
        break;
    }
    case TZ_FS_MSG_CMD_FILE_GET_ERRNO:ret=s->last_errno;break;
    default:fprintf(stderr,"storage: unsupported FS command=%#x\n",cmd);errno=ENOSYS;mutating=true;break;
    }
    if (effect) {
        *effect=(struct goodix_fs_effect){.write=changed,.failed=ret<0 && mutating};
        for (size_t i=0;i<sizeof(s->files)/sizeof(*s->files);i++)
            if (s->files[i]>=0 && s->sync_on_close[i]) effect->pending=true;
    }
    if (ret<0) s->last_errno=errno;
    memcpy((char *)mem+result_offset,&ret,4);
    if (ret<0) fprintf(stderr,"storage FS command=%#x return=%d errno=%d\n",cmd,ret,s->last_errno);
    explicit_bzero(req,sizeof(req));return 0;
}
#endif
