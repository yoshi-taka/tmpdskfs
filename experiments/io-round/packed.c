#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/ioctl.h>
static double ms(int id){
    struct timespec t;
    assert(!clock_gettime(id,&t));
    return t.tv_sec*1000.+t.tv_nsec/1e6;
}
static char data[16384],got[16385];
int main(int argc,char **argv){
    if(argc==3){
        int d=open(argv[1],O_DIRECTORY|O_RDONLY);
        assert(d>=0);
        if(atoi(argv[2]))assert(!ioctl(d,0xB701,0));
        assert(!syncfs(d));
        return 0;
    }
    assert(argc==7 && !chdir(argv[1]));
    int edits=!strcmp(argv[6],"repeat")?15:!strcmp(argv[6],"edit");
    int early=!strcmp(argv[6],"read"),warm=!strcmp(argv[6],"warm");
    int n=atoi(argv[2]),len=atoi(argv[3]),del=atoi(argv[4]);
    assert(len>=0 && len<=sizeof(data));
    int dir=open(".",O_DIRECTORY|O_RDONLY),img=open(argv[5],O_RDWR);
    assert(dir>=0 && (img>=0 || !strcmp(argv[5],"-")));
    memset(data,89,sizeof(data));
    double a=ms(1),c=ms(2);
    for(int i=0;i<n;i++){
        char name[32];sprintf(name,"%d",i);
        int f=open(name,O_CREAT|O_EXCL|O_RDWR,0600);
        assert(f>=0);
        memcpy(data,&i,4);
        if(len)assert(write(f,data,len)==len);
        if(early)assert(pread(f,got,len,0)==len&&!memcmp(data,got,len));
        for(int j=0;j<edits;j++)assert(pwrite(f,"X",1,100+j)==1);
        assert(!close(f));
    }
    double b=ms(1),cpu=ms(2)-c;
    for(int i=0;i<n*del/100;i++){
        char name[32];sprintf(name,"%d",i);
        assert(!unlink(name));
    }
    double u=ms(1);
    if(getenv("PACK"))assert(!ioctl(dir,0xB701,0));
    double p=ms(1);
    assert(!syncfs(dir));
    double s=ms(1);
    if(img>=0)assert(!fsync(img));
    double end=ms(1);
    if(getenv("TRACE")){
        char line[4096];
        FILE *stats=fopen("/sys/module/tmpdskfs/parameters/tmpdskfs_data_stats","r");
        assert(stats&&fgets(line,sizeof(line),stats));
        printf("{\"calls\":%lu,\"pack\":%.6f,",strtoul(strstr(line,"backing_calls=")+14,NULL,10),p-u);
        fclose(stats);
    }else printf("{\"pack\":%.6f,",p-u);
    memset(data+100,'X',edits);
    for(int i=n*del/100;i<n;i++){
        char name[32];sprintf(name,"%d",i);
        int f=open(name,O_RDONLY);
        assert(f>=0);
        memcpy(data,&i,4);
        if(!warm)assert(!posix_fadvise(f,0,0,POSIX_FADV_DONTNEED));
        assert(read(f,got,len+1)==len&&!memcmp(data,got,len));
        assert(!close(f));
    }
    double z=ms(1);
    printf("\"create\":%.6f,\"cpu\":%.6f,\"unlink\":%.6f,\"syncfs\":%.6f,\"backing\":%.6f,\"total\":%.6f,\"verify\":%.6f,\"throughRead\":%.6f}\n",b-a,cpu,u-b,s-p,end-s,end-a,z-end,z-a);
}
