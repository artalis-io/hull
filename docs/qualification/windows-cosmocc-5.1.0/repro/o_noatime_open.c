#define _GNU_SOURCE
#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
static void t(int d, const char *n, int fl){ errno=0; int fd=openat(d,"f",fl); printf("%-34s fd=%d errno=%d %s\n",n,fd,fd<0?errno:0,fd<0?strerror(errno):""); if(fd>=0) close(fd);}
int main(void){
  printf("O_NOATIME=%#x O_NOFOLLOW=%#x O_NONBLOCK=%#x\n",(unsigned)O_NOATIME,(unsigned)O_NOFOLLOW,(unsigned)O_NONBLOCK);
  int w=open("f",O_CREAT|O_WRONLY|O_TRUNC,0600); write(w,"x",1); close(w);
  int d=open(".",O_RDONLY|O_DIRECTORY);
  t(d,"RDONLY",O_RDONLY);
  t(d,"RDONLY|NOATIME",O_RDONLY|O_NOATIME);
  t(d,"RDONLY|CLOEXEC|NOFOLLOW|NONBLOCK",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
  t(d,"...|NOATIME (blob_store flags)",O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK|O_NOATIME);
  errno=0; int fd=open("f",O_RDONLY|O_NOATIME); printf("open(path) NOATIME fd=%d errno=%d\n",fd,fd<0?errno:0);
  unlink("f"); return 0; }
