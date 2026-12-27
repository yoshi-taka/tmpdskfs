#define _GNU_SOURCE
#include <assert.h>
#include <time.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
static double now(clockid_t id) {
    struct timespec t;
    assert(!clock_gettime(id,&t));
    return t.tv_sec*1000.+t.tv_nsec*1e-6;
}
static char src[1048576],buf[1048576];
int main(int argc,char **argv) {
    assert(argc==3 && !chdir(argv[1]));
    const char op=argv[2][0];
    int count=getenv("COUNT")?atoi(getenv("COUNT")):10000;
    memset(src,87,sizeof(src));
    memset(buf,3,sizeof(buf));
    double a=now(1),c=now(2);
    if(strchr("crdu",op)){
        for(int j=0;j<(op=='r'?3:1);j++)for(int i=0;i<count;i++){
            char name[32];
            sprintf(name,"%d",i);
            if(op=='u'){ assert(!unlink(name)); continue; }
            int f=open(name,op=='c'?O_CREAT|O_EXCL|O_RDWR:O_RDONLY,0600);
            assert(f>=0);
            memcpy(src,&i,4);
            if(op=='c')assert(write(f,src,501)==501);
            else if(op=='d')assert(!posix_fadvise(f,0,0,POSIX_FADV_DONTNEED));
            else assert(read(f,buf,502)==501&&!memcmp(buf,src,501));
            assert(!close(f));
        }
    }else{
        int f=open("big",strchr("ws",op)?O_CREAT|O_RDWR:O_RDONLY,0600);
        assert(f>=0);
        if(op=='s'){
            for(int i=0;i<100;i++){
                memcpy(src,&i,4);
                assert(pwrite(f,src,4096,0)==4096&&!fsync(f));
            }
            assert(pread(f,buf,4096,0)==4096&&!memcmp(src,buf,4096));
        }else if(op=='w'){
            for(int i=0;i<64;i++){
                memcpy(src,&i,4);
                assert(write(f,src,sizeof(src))==sizeof(src));
            }
        }else{
            for(int i=0;i<(op=='p'?1:64);i++){
                memcpy(src,&i,4);
                size_t size=op=='p'?4096:sizeof(src);
                assert(read(f,buf,size)==size&&!memcmp(buf,src,size));
            }
        }
        assert(!close(f));
    }
    printf("[%f,%f]\n",now(1)-a,now(2)-c);
}
