#define _COSMO_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <spawn.h>
#include <sys/wait.h>
#include <libc/dce.h>
#include <libc/nt/accounting.h>
#include <libc/nt/enum/processaccess.h>
#include <libc/nt/enum/status.h>
#include <libc/nt/errors.h>
#include <libc/nt/process.h>
#include <libc/nt/runtime.h>
extern char **environ;
static const char *op(long pid){ static char b[64]; int64_t h=OpenProcess(kNtProcessQueryLimitedInformation,0,(uint32_t)pid);
  if(!h){snprintf(b,sizeof b,"OpenProcess fail err=%u",GetLastError());return b;} uint32_t c=0; GetExitCodeProcess(h,&c); CloseHandle(h);
  snprintf(b,sizeof b,"OpenProcess ok %s",c==kNtStillActive?"STILL_ACTIVE":"exited"); return b; }
static const char *kz(long pid){ static char b[48]; errno=0; int r=kill((pid_t)pid,0); snprintf(b,sizeof b,"kill0=%d errno=%d",r,r?errno:0); return b; }
static void sigfile(long pid,const char*tag){ char p[128]; snprintf(p,sizeof p,"/C/ProgramData/cosmo/sig/%lx/%lx.pid",(pid&0xff800)>>11,pid);
  printf("  %s sigfile %s %s\n",tag,p,access(p,F_OK)==0?"EXISTS":"absent"); }
int main(int argc,char**argv){
  if(argc>1&&!strcmp(argv[1],"child")){ printf("  child: getpid=%d GetCurrentProcessId=%u getppid=%d\n",getpid(),GetCurrentProcessId(),getppid()); fflush(stdout);
    if(argc>2){FILE*f=fopen(argv[2],"w"); fprintf(f,"%d %u\n",getpid(),GetCurrentProcessId()); fclose(f); sleep(30);} return 0; }
  if(argc>1&&!strcmp(argv[1],"check")){ long p=atol(argv[2]); long w=atol(argv[3]);
    printf("  [%s] cosmo pid %ld: %s | %s\n",argv[4],p,kz(p),op(p)); printf("  [%s] win32 pid %ld: %s | %s\n",argv[4],w,kz(w),op(w)); sigfile(p,argv[4]); return 0; }
  printf("self: getpid=%d GetCurrentProcessId=%u | self %s | %s\n",getpid(),GetCurrentProcessId(),kz(getpid()),op(getpid()));
  pid_t c; char *av[]={argv[0],"child",0}; int rc=posix_spawn(&c,argv[0],0,0,av,environ);
  int st; waitpid(c,&st,0); printf("spawned child: rc=%d posix_spawn pid=%d\n",rc,c);
  printf("after reap: %s | %s\n",kz(c),op(c)); sigfile(c,"after reap");
  pid_t f=fork(); if(f==0){ printf("  fork child: getpid=%d GetCurrentProcessId=%u\n",getpid(),GetCurrentProcessId()); fflush(stdout); _exit(0);} waitpid(f,&st,0);
  printf("fork: parent saw pid=%d; after reap: %s | %s\n",f,kz(f),op(f)); sigfile(f,"fork after reap");
  return 0; }
