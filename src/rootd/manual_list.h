#pragma once
#include "rootd_devices.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/stat.h>

typedef struct {
    char ids[DEVICE_LIMIT][DEVICE_ID_SIZE];
    size_t count;
} ManualList;

static bool manual_list_has(const ManualList *list, const char *id) {
    for (size_t i=0; i<list->count; ++i)
        if (!strcmp(list->ids[i],id)) return true;
    return false;
}

// Stored separately from factory bonds. File names are local adapter addresses,
// never caller-supplied paths. Only rootd writes this small preference file.
static bool manual_list_file(const char *dir, const char *adapter, ManualList *list, bool save) {
    if (!dir || dir[0]!='/' || !dir[1] || !device_adapter_valid(adapter)) return false;
    char path[128];
    if (snprintf(path,sizeof path,"%s/manual-%s",dir,adapter)>=(int)sizeof path) return false;
    if (!save) {
        list->count=0;
        int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
        if (fd<0) return false;
        struct stat st;
        FILE *f=fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_uid==geteuid() ? fdopen(fd,"r") : NULL;
        if (!f) { close(fd); return false; }
        char id[DEVICE_ID_SIZE+1];
        while (list->count<DEVICE_LIMIT && fgets(id,sizeof id,f)) {
            id[strcspn(id,"\n")]=0;
            if (device_id_valid(id)) strcpy(list->ids[list->count++],id);
        }
        fclose(f);
        return true;
    }
    if (list->count>DEVICE_LIMIT) return false;
    // The bridge may not have saved a bond yet. Create the private
    // preference directory without following links in its parent chain.
    char parent[sizeof path];
    strcpy(parent,dir); // the full path above already fit
    for (char *end=parent+1;;++end) {
        if (*end && *end!='/') continue;
        const bool last=!*end;
        *end=0;
        struct stat st;
        if (lstat(parent,&st)) {
            if (errno!=ENOENT || (mkdir(parent,0700) && errno!=EEXIST) || lstat(parent,&st))
                return false;
        }
        if (!S_ISDIR(st.st_mode) || (st.st_uid!=geteuid() && (last || st.st_uid!=0)) ||
            ((st.st_mode & 0022) && (last || !(st.st_mode & S_ISVTX)))) return false;
        if (last) break;
        *end='/';
    }
    char tmp[144];
    snprintf(tmp,sizeof tmp,"%s.XXXXXX",path);
    int fd=mkostemp(tmp,O_CLOEXEC);
    if (fd<0) return false;
    bool ok=true;
    for (size_t i=0;i<list->count && ok;i++)
        ok=device_id_valid(list->ids[i]) && dprintf(fd,"%s\n",list->ids[i])==DEVICE_ID_SIZE;
    if (fsync(fd)) ok=false;
    if (close(fd) || !ok || rename(tmp,path)) { unlink(tmp); return false; }
    return true;
}
