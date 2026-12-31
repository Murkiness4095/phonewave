/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Host file services for goodixfp64: the FS (0x0a) and GPFS (0x7000)
 * listeners. The three factory calibration names are served read-only from
 * this unit's persist copy. Everything under the template root lives in a
 * private Linux directory, bounded in names, count and size. No other path
 * is opened, and only path metadata is logged, never contents.
 * Wire definitions: Qualcomm minkipc libfsservice headers.
 */
#include <pthread.h>
#include "goodix-files.h"
#undef MSGV
#undef MSGD
#include "gpfs_msg.h"

struct goodix_storage;
struct goodix_listener {
    struct qcomtee_object callback;
    struct qcomtee_object *memory;
    struct goodix_storage *storage;
    size_t size;
    uint32_t id,is64;
};
struct goodix_storage {
    struct qcomtee_object *registration;
    struct goodix_listener *listeners[2];
    pthread_t worker;
    int started,initialized;
    struct goodix_files fs;
};
/* GPFS backup requests preserve the previous private blob before writing.
 * Calibration paths and unbounded backup chains are never writable. */
static int storage_backup(struct goodix_storage *s,int source,const char *path)
{
    char name[80];
    if (storage_name(&s->fs,path,name)!=1) {errno=EROFS;return -1;}
    if (strstr(name,".bak.bak")) {errno=EINVAL;return -1;}
    char backup[TZ_CM_MAX_NAME_LEN];
    int length=snprintf(backup,sizeof(backup),"%s.bak",path);
    if (length<0 || length>=(int)sizeof(backup)) {errno=ENAMETOOLONG;return -1;}
    int target=storage_openat(&s->fs,backup,O_RDWR|O_CREAT);
    if (target<0) return -1;
    uint8_t buffer[4096];off_t offset=0;int ret=0;
    for (;;) {
        ssize_t count=pread(source,buffer,sizeof(buffer),offset);
        if (count<0 && errno==EINTR) continue;
        if (count<0) {ret=-1;break;}
        if (!count) break;
        ssize_t written=0;
        while (written<count) {
            ssize_t n=pwrite(target,buffer+written,count-written,offset+written);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) {ret=-1;break;}
            written+=n;
        }
        if (ret) break;
        offset+=count;
    }
    explicit_bzero(buffer,sizeof(buffer));
    if (!ret && (ftruncate(target,offset) || fsync(target) || fsync(s->fs.store))) ret=-1;
    int saved=errno;close(target);errno=saved;return ret;
}
/* GPFS: legacy operations 0..3 (read, write, remove, rename) and the newer
 * data/persist variants 4..11 map onto the same four by cmd % 4. */
static int storage_gp(struct goodix_listener *l)
{
    struct goodix_storage *s=l->storage;
    void *mem=qcomtee_memory_object_addr(l->memory);size_t size=l->size;
    uint32_t cmd;memcpy(&cmd,mem,4);
    if (cmd==TZ_GPFS_MSG_CMD_GPFS_VERSION) {
        memset(mem,0,size);tz_gpfile_version_rsp_t *o=mem;o->cmd_id=cmd;o->version=2;return 0;
    }
    if (cmd>11 || size<sizeof(tz_gpfile_write_req_t)) return 2;
    unsigned char *req=malloc(size);
    if (!req) return 2;
    memcpy(req,mem,size);memset(mem,0,size);memcpy(mem,&cmd,4);
    uint32_t op=cmd%4;int fd=-1,ret=-1;errno=0;
    storage_log(l->id,cmd,(char *)req+4);
    if (op==0 || op==1) {
        const tz_gpfile_read_req_t *r=(void *)req;
        /* The app sizes its chunks to the registered buffer, past the
         * nominal 500 KiB arrays: what fits after the header is allowed. */
        size_t header=op?offsetof(tz_gpfile_write_req_t,buf):offsetof(tz_gpfile_read_rsp_t,buf);
        size_t cap=size>header?size-header:0;
        if (r->offset<0 || r->count>cap || (uint64_t)r->offset+r->count>GOODIX_STORE_LIMIT) {errno=EINVAL;goto done;}
        fd=storage_openat(&s->fs,r->pathname,op?O_RDWR|O_CREAT:O_RDONLY);
        if (fd<0) goto done;
        uint32_t moved=0;
        if (op) {
            const tz_gpfile_write_req_t *w=(void *)req;
            if (w->backup && storage_backup(s,fd,r->pathname)) goto done;
            while (moved<r->count) {
                ssize_t n=pwrite(fd,w->buf+moved,r->count-moved,(off_t)r->offset+moved);
                if (n<0 && errno==EINTR) continue;
                if (n<=0) goto done;
                moved+=(uint32_t)n;
            }
            if (fsync(fd) || fsync(s->fs.store)) goto done;
            ((tz_gpfile_write_rsp_t *)mem)->num_bytes_written=moved;
        } else {
            tz_gpfile_read_rsp_t *o=mem;
            while (moved<r->count) {
                ssize_t n=pread(fd,o->buf+moved,r->count-moved,(off_t)r->offset+moved);
                if (n<0 && errno==EINTR) continue;
                if (n<0) goto done;
                if (!n) break;
                moved+=(uint32_t)n;
            }
            o->num_bytes_read=moved;
        }
        ret=0;
    } else if (op==2) {
        ret=storage_unlink(&s->fs,(char *)req+4);
    } else {
        const tz_gpfile_rename_req_t *r=(void *)req;
        ret=storage_rename(&s->fs,r->from,r->to);
    }
 done:
    if (fd>=0) close(fd);
    int error=ret?(errno?errno:EIO):0;
    ((tz_gpfile_err_rsp_t *)mem)->err=error;
    if (error && op<=1) fprintf(stderr,"storage GPFS command=%u error=%d offset=%d count=%u\n",cmd,error,
        ((tz_gpfile_read_req_t *)req)->offset,((tz_gpfile_read_req_t *)req)->count);
    else if (error) fprintf(stderr,"storage GPFS command=%u error=%d\n",cmd,error);
    explicit_bzero(req,size);free(req);return 0;
}
static qcomtee_result_t storage_dispatch(struct qcomtee_object *object,qcomtee_op_t op,
                                         struct qcomtee_param *p,int n)
{
    if (op==1 && !n) return 0;
    if (op || n!=6 || p[0].attr!=QCOMTEE_UBUF_OUTPUT || p[1].attr!=QCOMTEE_UBUF_OUTPUT || p[1].ubuf.size<4) return 2;
    for (int i=2;i<6;i++) if (p[i].attr!=QCOMTEE_OBJREF_OUTPUT) return 2;
    struct goodix_listener *l=container_of(object,struct goodix_listener,callback);
    int ret=l->id==FILE_SERVICE_ID?storage_fs(&l->storage->fs,qcomtee_memory_object_addr(l->memory),l->size):storage_gp(l);
    /* Output buffers have a capacity but no address; keep the reply alive. */
    p[0].ubuf.addr=NULL;p[0].ubuf.size=0;
    l->is64=1;p[1].ubuf.addr=&l->is64;p[1].ubuf.size=4;
    for (int i=2;i<6;i++) p[i].object=NULL;
    return ret;
}
static int storage_supported(qcomtee_op_t op) {return op<=1 || op==QCOMTEE_OBJREF_OP_RELEASE;}
static void storage_release(struct qcomtee_object *o)
{
    struct goodix_listener *l=container_of(o,struct goodix_listener,callback);
    if (l->memory) {explicit_bzero(qcomtee_memory_object_addr(l->memory),l->size);qcomtee_memory_object_release(l->memory);}
    free(l);
}
static void storage_error(struct qcomtee_object *o,int e) {(void)o;if (e) fprintf(stderr,"storage callback error=%d\n",e);}
static struct qcomtee_object_ops storage_ops={.release=storage_release,.dispatch=storage_dispatch,
    .error=storage_error,.supported=storage_supported};
static void *storage_worker(void *root)
{
    for (;;) {pthread_testcancel();if (qcomtee_object_process_one(root)) break;}
    return NULL;
}
/* Call after the app is unloaded: releasing the registration unregisters
 * only our listeners. */
static void storage_stop(struct goodix_storage *s)
{
    if (!s->initialized) return;
    if (s->registration) {qcomtee_object_refs_dec(s->registration);s->registration=NULL;}
    if (s->started) {pthread_cancel(s->worker);pthread_join(s->worker,NULL);s->started=0;}
    for (int i=0;i<2;i++) if (s->listeners[i]) {qcomtee_object_refs_dec(&s->listeners[i]->callback);s->listeners[i]=NULL;}
    for (int i=0;i<8;i++) if (s->fs.files[i]>=0) {close(s->fs.files[i]);s->fs.files[i]=-1;}
    if (s->fs.calibration>=0) close(s->fs.calibration);
    if (s->fs.store>=0) close(s->fs.store);
    s->fs.calibration=s->fs.store=-1;s->initialized=0;
}
static int storage_open_dir(const char *path,int create)
{
    if (create && mkdir(path,0700) && errno!=EEXIST) return -1;
    int fd=open(path,O_RDONLY|O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW);
    struct stat st;
    if (fd>=0 && create && (fstat(fd,&st) || st.st_uid!=0 || (st.st_mode&077))) {close(fd);errno=EACCES;return -1;}
    return fd;
}
static int storage_start(struct goodix_storage *s,struct qcomtee_object *root,struct qcomtee_object *env,
                         const char *calibration,const char *store,bool own_gpfs)
{
    s->initialized=1;s->fs.calibration=s->fs.store=-1;
    for (int i=0;i<8;i++) s->fs.files[i]=-1;
    s->fs.calibration=storage_open_dir(calibration,0);
    if (s->fs.calibration<0) {perror(calibration);goto fail;}
    s->fs.store=storage_open_dir(store,1);
    if (s->fs.store<0) {perror(store);goto fail;}
    struct stat calibration_stat,store_stat;
    if (fstat(s->fs.calibration,&calibration_stat) || fstat(s->fs.store,&store_stat) ||
        (calibration_stat.st_dev==store_stat.st_dev && calibration_stat.st_ino==store_stat.st_ino)) {
        errno=EINVAL;perror("calibration and template directories must differ");goto fail;
    }
    uint32_t id=87;struct qcomtee_param args[]={in(&id,4),newobj()};
    if (invoke(env,"open IRegisterListenerCBO",0,args,2)) goto fail;
    s->registration=args[1].object;
    int err=pthread_create(&s->worker,NULL,storage_worker,root);
    if (err) {errno=err;perror("storage thread");goto fail;}
    s->started=1;
    for (int i=0;i<2;i++) {
        /* GPFS is the shared credential storage service's unless the caller
         * serves it, so a Gatekeeper call can run during Goodix enrollment. */
        if (i==1 && !own_gpfs) continue;
        struct goodix_listener *l=calloc(1,sizeof(*l));
        if (!l) goto fail;
        l->storage=s;l->id=i?GPFILE_SERVICE_ID:FILE_SERVICE_ID;l->size=i?GPFILE_SERVICE_BUF_LEN:FILE_SERVICE_BUF_LEN;
        if (qcomtee_object_cb_init(&l->callback,&storage_ops,root)) {free(l);goto fail;}
        s->listeners[i]=l;
        if (qcomtee_memory_object_alloc(l->size,root,&l->memory)) goto fail;
        memset(qcomtee_memory_object_addr(l->memory),0,l->size);
        /* A successful invoke hands one reference to QTEE, even on rejection. */
        qcomtee_object_refs_inc(&l->callback);
        struct qcomtee_param reg[]={in(&l->id,4),obj(&l->callback),obj(l->memory)};
        qcomtee_result_t status=UINT32_MAX;
        int r=qcomtee_object_invoke(s->registration,0,reg,3,&status);
        fprintf(stderr,"register listener %#x: transport=%d service=%d\n",l->id,r,(int32_t)status);
        if (r) qcomtee_object_refs_dec(&l->callback);
        if (r || status) goto fail;
    }
    return 0;
 fail:
    storage_stop(s);return -1;
}
