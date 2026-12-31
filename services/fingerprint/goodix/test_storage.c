/* SPDX-License-Identifier: LGPL-2.1-or-later */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "qcomtee_object.h"
#include "qcomtee_object_types.h"
static struct qcomtee_param in(void *p,size_t n) {return (struct qcomtee_param){.attr=QCOMTEE_UBUF_INPUT,.ubuf={p,n}};}
static struct qcomtee_param obj(struct qcomtee_object *o) {return (struct qcomtee_param){.attr=QCOMTEE_OBJREF_INPUT,.object=o};}
static struct qcomtee_param newobj(void) {return (struct qcomtee_param){.attr=QCOMTEE_OBJREF_OUTPUT};}
static int invoke(struct qcomtee_object *o,const char *s,uint32_t op,struct qcomtee_param *p,int n)
{(void)o;(void)s;(void)op;(void)p;(void)n;assert(!"Unexpected TEE call in host storage test");return -1;}
#include "goodix-storage.h"

static char *path(char buffer[256],const char *name)
{assert(strlen(name)<256);memset(buffer,0,256);strcpy(buffer,name);return buffer;}
static int fs_open(struct goodix_files *s, unsigned char *frame, const char *name, int flags)
{
    tz_file_open_req_t req={.cmd_id=TZ_FS_MSG_CMD_FILE_OPEN,.flags=flags};
    path(req.pathname,name);
    memcpy(frame,&req,sizeof(req));
    assert(!storage_fs(s,frame,FILE_SERVICE_BUF_LEN,NULL));
    return ((tz_file_open_rsp_t *)frame)->ret;
}

static void fs_close(struct goodix_files *s, unsigned char *frame, int handle)
{
    tz_file_close_req_t req={.cmd_id=TZ_FS_MSG_CMD_FILE_CLOSE,.fd=handle};
    memcpy(frame,&req,sizeof(req));
    assert(!storage_fs(s,frame,FILE_SERVICE_BUF_LEN,NULL));
    assert(((tz_file_close_rsp_t *)frame)->ret==0);
}

static void cepheus_storage(struct goodix_files *s)
{
    unsigned char frame[FILE_SERVICE_BUF_LEN]={0};
    for (size_t i=0;i<sizeof(s->files)/sizeof(*s->files);i++) s->files[i]=-1;
    s->cepheus=true;
    const char *group="/data/vendor/goodix/cepheus/template.bin";
    const char *root="/data/vendor/goodix/template.bin";
    assert(fs_open(s,frame,"/data/vendor/goodix/cepheus/../template.bin",O_RDWR|O_CREAT)<0);
    assert(fs_open(s,frame,"/data/vendor/goodix/other/template.bin",O_RDWR|O_CREAT)<0);
    assert(fs_open(s,frame,"/persist/goodix/cali_data_0.so",O_RDWR|O_TRUNC)<0);
    int a=fs_open(s,frame,root,O_RDWR|O_CREAT|O_EXCL);
    int b=fs_open(s,frame,group,O_RDWR|O_CREAT|O_EXCL);
    assert(a>=0 && b>=0);
    tz_file_write_req_t write_req={.cmd_id=TZ_FS_MSG_CMD_FILE_WRITE,.fd=b,.buf={'g'},.count=1};
    memcpy(frame,&write_req,sizeof(write_req));
    struct goodix_fs_effect effect;
    assert(!storage_fs(s,frame,sizeof(frame),&effect) && ((tz_file_write_rsp_t *)frame)->ret==1);
    assert(effect.write && !effect.failed && effect.pending);
    fs_close(s,frame,a);
    fs_close(s,frame,b);
    b=fs_open(s,frame,group,O_RDONLY);
    assert(b>=0);
    tz_file_read_req_t read_req={.cmd_id=TZ_FS_MSG_CMD_FILE_READ,.fd=b,.count=2};
    memcpy(frame,&read_req,sizeof(read_req));
    assert(!storage_fs(s,frame,sizeof(frame),&effect));
    assert(!effect.write && !effect.failed && !effect.pending);
    const tz_file_read_rsp_t *reply=(const void *)frame;
    assert(reply->ret==1 && reply->buf[0]=='g');
    fs_close(s,frame,b);
    int fd=storage_openat(s,(char[256]){"/data/vendor/goodix/template.bin"},O_RDWR);
    struct stat st;
    assert(fd>=0 && !fstat(fd,&st) && st.st_size==0);
    assert(!ftruncate(fd,GOODIX_STORE_LIMIT));
    close(fd);
    a=fs_open(s,frame,root,O_WRONLY|O_APPEND);
    assert(a>=0);
    write_req.fd=a;
    memcpy(frame,&write_req,sizeof(write_req));
    assert(!storage_fs(s,frame,sizeof(frame),&effect) && ((tz_file_write_rsp_t *)frame)->ret==-1);
    assert(!effect.write && effect.failed && effect.pending);
    fs_close(s,frame,a);
    s->cepheus=false;
    puts("PASS: Cepheus callback paths are isolated and append respects the file size cap");
}

int main(int argc,char **argv)
{
    assert(argc==2);assert(!chdir(argv[1]));umask(077);
    assert(!mkdir("calibration",0700) && !mkdir("store",0700));
    struct goodix_storage s={.fs={.calibration=open("calibration",O_RDONLY|O_DIRECTORY),.store=open("store",O_RDONLY|O_DIRECTORY)}};
    assert(s.fs.calibration>=0 && s.fs.store>=0);
    int fd=openat(s.fs.calibration,"cali_data_0.so",O_WRONLY|O_CREAT|O_EXCL,0600);
    assert(fd>=0 && write(fd,"factory",7)==7);close(fd);
    char input[256],name[80];
    assert(storage_name(&s.fs,path(input,"/persist/goodix/cali_data_0.so"),name)==0);
    fd=storage_openat(&s.fs,input,O_RDONLY);assert(fd>=0);close(fd);
    assert(storage_openat(&s.fs,input,O_RDWR|O_TRUNC)<0 && errno==EROFS);
    assert(storage_unlink(&s.fs,input)<0 && errno==EROFS);
    assert(storage_rename(&s.fs,input,path((char[256]){0},"/data/vendor/goodix/stolen"))<0 && errno==EROFS);
    static const char *bad[]={"/etc/shadow","/data/vendor/goodix/../calibration/cali_data_0.so","/data/vendor/goodix/.hidden", "/persist/goodix/not-calibration", "/data/vendor/goodix/sub/file"};
    for (unsigned i=0;i<sizeof(bad)/sizeof(*bad);i++) assert(storage_name(&s.fs,path(input,bad[i]),name)<0);
    memset(input,'x',sizeof(input));assert(storage_name(&s.fs,input,name)<0);
    puts("PASS: calibration read-only and unrecognized/traversal paths denied");
    path(input,"/data/vendor/goodix/template.bin");
    fd=storage_openat(&s.fs,input,O_RDWR|O_CREAT|O_EXCL);assert(fd>=0 && write(fd,"native",6)==6);close(fd);
    assert(storage_openat(&s.fs,input,O_RDWR|O_CREAT|O_EXCL)<0 && errno==EEXIST);
    fd=storage_openat(&s.fs,input,O_RDWR);assert(fd>=0 && !storage_backup(&s,fd,input));
    assert(pwrite(fd,"fresh!",6,0)==6);close(fd);
    fd=storage_openat(&s.fs,path(input,"/data/vendor/goodix/template.bin.bak"),O_RDONLY);
    char previous[8]={0};assert(fd>=0 && read(fd,previous,6)==6 && !strcmp(previous,"native"));close(fd);
    puts("PASS: private GPFS backups preserve the previous blob before overwrite");
    assert(!symlinkat("../calibration/cali_data_0.so",s.fs.store,"symlink"));
    assert(storage_openat(&s.fs,path(input,"/data/vendor/goodix/symlink"),O_RDWR|O_TRUNC)<0);
    assert(!linkat(s.fs.calibration,"cali_data_0.so",s.fs.store,"hardlink",0));
    assert(storage_openat(&s.fs,path(input,"/data/vendor/goodix/hardlink"),O_RDWR|O_TRUNC)<0);
    assert(!mkfifoat(s.fs.store,"fifo",0600));
    assert(storage_openat(&s.fs,path(input,"/data/vendor/goodix/fifo"),O_RDONLY)<0);
    char factory[8]={0};fd=openat(s.fs.calibration,"cali_data_0.so",O_RDONLY);
    assert(fd>=0 && read(fd,factory,7)==7 && !strcmp(factory,"factory"));close(fd);
    puts("PASS: symlinks, hard links and nonregular files cannot escape the private store");
    cepheus_storage(&s.fs);
    fd=openat(s.fs.store,"oversized",O_RDWR|O_CREAT|O_EXCL,0600);assert(fd>=0);
    assert(!ftruncate(fd,GOODIX_STORE_LIMIT+1));close(fd);
    assert(storage_openat(&s.fs,path(input,"/data/vendor/goodix/oversized"),O_RDWR)<0);
    for (unsigned i=0;i<GOODIX_STORE_FILES;i++) {
        snprintf(name,sizeof(name),"limit-%u",i);fd=openat(s.fs.store,name,O_WRONLY|O_CREAT|O_EXCL,0600);assert(fd>=0);close(fd);
    }
    assert(storage_openat(&s.fs,path(input,"/data/vendor/goodix/excess"),O_RDWR|O_CREAT)<0 && errno==ENOSPC);
    puts("PASS: file size/count bounds enforced; factory data unchanged");
    close(s.fs.store);close(s.fs.calibration);return 0;
}
