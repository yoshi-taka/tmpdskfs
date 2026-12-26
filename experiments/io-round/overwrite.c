#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

int main(int argc, char **argv)
{
    assert(argc == 6);
    int n = atoi(argv[2]), size = atoi(argv[3]), delta = atoi(argv[4]);
    const char *op = argv[5];
    char *data = malloc(size), *got = malloc(size);
    assert(data && got && !chdir(argv[1]));
    for (int i=0;i<n;i++) {
        char name[64];
        sprintf(name,"file-%d",i);
        int fd = open(name,O_RDWR | (op[0]=='i' ? O_CREAT|O_EXCL : 0),0600);
        assert(fd>=0);
        memset(data,i%113,size);
        if (op[0]=='i') {
            assert(write(fd,data,size)==size);
        } else if (op[0]=='d') {
            assert(!posix_fadvise(fd,0,0,POSIX_FADV_DONTNEED));
        } else {
            memset(data+delta,128+i%113,size-delta);
            if (op[0]=='w') {
                assert(pwrite(fd,data+delta,size-delta,delta)==size-delta);
            } else {
                struct stat st;
                assert(!fstat(fd,&st) && st.st_size==size);
                assert(pread(fd,got,size,0)==size);
                assert(!memcmp(data,got,size));
            }
        }
        assert(!close(fd));
    }
    return 0;
}
