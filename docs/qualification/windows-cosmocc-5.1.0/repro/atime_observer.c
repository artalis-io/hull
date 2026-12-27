#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/time.h>
int main(int argc,char**argv){ const char*m=argv[1],*p=argv[2]; char c[8]; int f;
 if(!strcmp(m,"mk")){f=open(p,O_CREAT|O_WRONLY|O_TRUNC,0600); write(f,"hello",5); close(f);
   struct timeval t[2]={{time(0)-172800,0},{time(0)-172800,0}}; return utimes(p,t);}
 if(!strcmp(m,"stat")){struct stat s; return stat(p,&s);}
 if(!strcmp(m,"read")){f=open(p,O_RDONLY); if(f<0)return 1; read(f,c,5); close(f); return 0;}
 if(!strcmp(m,"noatime")){f=open(p,O_RDONLY|O_NOATIME); if(f<0){printf("errno=%d\n",errno);return 1;} read(f,c,5); close(f); return 0;}
 if(!strcmp(m,"blobflags")){f=open(p,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK); if(f<0)return 1; struct stat s; fstat(f,&s); read(f,c,5); close(f); return 0;}
 if(!strcmp(m,"restore")){f=open(p,O_RDONLY); struct stat s; fstat(f,&s); read(f,c,5);
   struct timespec ts[2]={s.st_atim,{0,UTIME_OMIT}}; int r=futimens(f,ts); close(f); return r;}
 return 2; }
