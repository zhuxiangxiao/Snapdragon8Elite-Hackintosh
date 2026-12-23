/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>
/* Reuse sha256_fd(int, uint8_t[32]) and bindfs_mount(src, dst) from mount-runtime.c */
// sha256_fd: mount-runtime.c digest()'s CC_SHA256 read loop over an already-open fd.
static int sha256_fd(int fd, uint8_t out[32])
{
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    unsigned char buffer[32768];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) CC_SHA256_Update(&c, buffer, (CC_LONG)n);
    if (n < 0) return 0;
    CC_SHA256_Final(out, &c);
    return 1;
}
// bindfs_mount: mount-runtime.c overlay()'s call - bindfs takes the source as a C string (the
// pinned XNU bindfs_mount copies user_data with copyinstr), read-only overlay of src over dst.
static int bindfs_mount(const char *src, const char *dst)
{
    return mount("bindfs", dst, MNT_RDONLY | MNT_UNION, (void *)src);
}
#define BASE  "/private/var/piano"
#define STAGE "/private/var/piano/dynamic-island"
#define SRC   "/private/var/piano/dynamic-island/MacOS"
#define BIN   "/private/var/piano/dynamic-island/MacOS/MenuBarAgent"
#define MAN   "/private/var/piano/dynamic-island/MenuBarAgent.sha256"
#define DST   "/System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS"
static int ok_stat(int fd, mode_t k){struct stat s;return !fstat(fd,&s)&&(s.st_mode&S_IFMT)==k&&!s.st_uid&&!(s.st_mode&0022);}
static int ok_dir(const char *p){int fd=open(p,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);if(fd<0)return 0;int r=ok_stat(fd,S_IFDIR);close(fd);return r;}
static int unhex(const char *h,uint8_t o[32]){for(int i=0;i<32;++i){unsigned a=(uint8_t)h[2*i],b=(uint8_t)h[2*i+1];unsigned x=a-'0'<10?a-'0':(a|32)-'a'<6?(a|32)-'a'+10:99,y=b-'0'<10?b-'0':(b|32)-'a'<6?(b|32)-'a'+10:99;if(x>15||y>15)return 0;o[i]=(uint8_t)((x<<4)|y);}return 1;}
int main(void){
    struct statfs sf;
    if(!statfs(DST,&sf)&&!strcmp(sf.f_fstypename,"bindfs")&&!strcmp(sf.f_mntonname,DST))return 0;
    if(!ok_dir(BASE)||!ok_dir(STAGE)||!ok_dir(SRC)||!ok_dir(DST))return 1;
    int hf=open(MAN,O_RDONLY|O_NOFOLLOW);if(hf<0)return 2;
    char hx[64];uint8_t exp[32],act[32];
    int hok=read(hf,hx,64)==64&&ok_stat(hf,S_IFREG)&&unhex(hx,exp);close(hf);if(!hok)return 3;
    int bf=open(BIN,O_RDONLY|O_NOFOLLOW);if(bf<0)return 4;
    struct stat bs;int bok=!fstat(bf,&bs)&&bs.st_size>4096&&(bs.st_mode&0111)&&ok_stat(bf,S_IFREG)&&sha256_fd(bf,act);
    close(bf);if(!bok||memcmp(act,exp,32))return 5;
    return bindfs_mount(SRC,DST)?6:0;
}
