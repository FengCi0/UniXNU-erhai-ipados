// SPDX-License-Identifier: BSD-2-Clause-Patent
// Cache location probing for the staged 24A446 Metal plugin only.
#pragma once
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace erhai_cache {
enum Route : unsigned { Fallback, Darwin, Container, Service, Metal, Explicit, Group };
inline bool durable(const char *s) {
    if (!s || s[0]!='/' || !s[1] || std::strlen(s)>=960) return false;
    for (const char *p=s; *p; ) {
        while (*p=='/') ++p;
        const char *q=p;
        while (*q && *q!='/') ++q;
        const size_t n=size_t(q-p);
        if ((n==1 && *p=='.') || (n==2 && !std::memcmp(p,"..",2)) ||
            (n==3 && !std::memcmp(p,"tmp",3)) || (n==5 && !std::memcmp(p,"empty",5)))
            return false;
        p=q;
    }
    return true;
}

// Cache roots come from the OS or the two signed job identities. Never
// change modes or owners, mkdir an ancestor or use another service's files.
inline int child(int parent,const char *part) {
    if (!part || !*part || std::strchr(part,'/') || !std::strcmp(part,".") || !std::strcmp(part,"..")) {
        errno=EINVAL;
        return -1;
    }
    int fd=::openat(parent,part,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (fd<0 && errno==ENOENT) {
        if (::mkdirat(parent,part,0700) && errno!=EEXIST) return -1;
        fd=::openat(parent,part,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    }
    return fd;
}

inline int probe(const char *base,const char *service,bool metal,char *out,size_t capacity) {
    if (!durable(base) || !out || !capacity) return EINVAL;
    const char *leaf="NativeAdrenoMetalV2-air-cache";
    char path[1024];
    const bool nested=service && *service;
    const int n=std::snprintf(path,sizeof path,"%s%s%s%s%s",base,base[std::strlen(base)-1]=='/'?"":"/",
                              nested?service:"",nested?"/":"",leaf);
    if (n<0 || size_t(n)>=sizeof path || size_t(n)>=capacity) return ENAMETOOLONG;
    int dir=::open(base,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (dir<0) return errno;
    if (nested) {
        const int next=child(dir,service);
        const int error=errno;
        ::close(dir);
        if (next<0) return error;
        dir=next;
    }
    int fd=child(dir,leaf);
    const int error=errno;
    ::close(dir);
    if (fd<0) return error;
    struct stat st{};
    int rc=0;
    if (::fstat(fd,&st)) rc=errno;
    else if (!S_ISDIR(st.st_mode) || st.st_uid!=::geteuid() || (st.st_mode & 0022)) rc=EACCES;
    // Prove the layout used by the actual cache. The Metal namespace
    // expects flat functions*.data names. Other roots need two shards.
    if (!rc && !metal) {
        for (unsigned depth=0;depth<2;++depth) {
            int next=child(fd,"00");
            if (next<0) {rc=errno;break;}
            ::close(fd);
            fd=next;
            if (::fstat(fd,&st) || st.st_uid!=::geteuid() || (st.st_mode&0022)) {rc=EACCES;break;}
        }
    }
    if (!rc) {
        char name[80];
        std::snprintf(name,sizeof name,metal?"functions%u%010u.data.tmp":".probe-%u-%010u.tmp",
                      unsigned(getpid()),unsigned(arc4random()));
        int file=::openat(fd,name,O_CREAT|O_EXCL|O_CLOEXEC|O_RDWR|O_NOFOLLOW,0600);
        if (file<0) rc=errno;
        else {
            char b=0;
            if (::write(file,"a",1)!=1 || ::pread(file,&b,1,0)!=1 || b!='a') rc=errno?errno:EIO;
            if (::close(file) && !rc) rc=errno;
            if (::unlinkat(fd,name,0) && !rc) rc=errno;
        }
    }
    ::close(fd);
    if (!rc) std::memcpy(out,path,size_t(n)+1);
    return rc;
}

// 24A446 obtains the finished-artwork URL from its system group, separately
// from AIR. Never synthesize a group, container metadata or cache records.
// Accept only the service's own version subdirectory under that group.
inline int iconStore(const char *parent,const char *suffix,unsigned &created) {
    created=0;
    if (!durable(parent) || !suffix || !*suffix || strlen(suffix)>128 ||
        !strcmp(suffix,".") || !strcmp(suffix,"..") || strchr(suffix,'/')) return EINVAL;
    int fd=open(parent,O_RDONLY|O_DIRECTORY|O_NOFOLLOW_ANY|O_CLOEXEC);
    if (fd<0) return errno;
    const char *parts[]={"com.apple.IconsCache",suffix};
    for (unsigned i=0;i<2;i++) {
        struct stat st{};
        if (fstat(fd,&st)) {int rc=errno;close(fd);return rc;}
        int next=openat(fd,parts[i],O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        if (next<0 && errno==ENOENT) {
            // No broader access than the container's cache directory. Do
            // not touch the permissions of a racing or existing directory.
            if (!mkdirat(fd,parts[i],st.st_mode&0755)) created|=1u<<i;
            else if (errno!=EEXIST) {int rc=errno;close(fd);return rc;}
            next=openat(fd,parts[i],O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
        }
        const int err=errno;
        close(fd);
        if (next<0) return err;
        fd=next;
    }
    const int rc=faccessat(fd,".",W_OK|X_OK,0)==0?0:errno;
    close(fd);
    return rc;
}

}
