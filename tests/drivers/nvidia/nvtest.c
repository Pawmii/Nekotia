// Linux ABI client. Keep this definition independent of the driver's bridge.
#define _GNU_SOURCE 1
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

struct process_info {
    uint32_t pid, flags, flat_pid_namespace, administrator, access_mask, euid, euid_available, reserved;
    char name[24];
};
_Static_assert(sizeof(struct process_info)==56,"process snapshot ABI");
#define PID_ARG(cmd, fd) (((unsigned long)(cmd) << 32) | (uint32_t)(fd))

struct version { unsigned cmd, reply; char string[64]; };
#define CHECK_VERSION _IOWR('F', 210, struct version)
#define CHECK(expr) do { if (!(expr)) { printf("nvtest line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; } } while (0)
#ifndef NEKO_NV_FW_REJECTION
#define NEKO_NV_FW_REJECTION 0
#endif

#if NEKO_NV_FW_REJECTION == 0
static const char *reservation_name(int result) {
    static const char *names[]={"none","software-held","invalid","busy","active-display","unknown-display",
        "active-DMA","active-IRQ","invalid-config","resource-conflict","exhausted","stale"};
    return result>=0 && (size_t)result<sizeof(names)/sizeof(names[0]) ? names[result] : "unavailable";
}
static void identity_line(void) {
    // NEKOSYS1 public stage1 build tag: magic + seven uint32_t fields, then 32-byte SHA-256.
    // This labels the actual guest module, not a host git revision or private signing key.
    uint8_t header[68];
    char tag[17]="unavailable";
    int image=open("/lib/drivers/nvidia.drv",O_RDONLY);
    if (image>=0) {
        size_t n=0;
        while (n<sizeof(header)) {
            ssize_t got=read(image,header+n,sizeof(header)-n);
            if (got<=0) break;
            n+=(size_t)got;
        }
        close(image);
        if (n==sizeof(header) && !memcmp(header,"NEKOSYS1",8)) {
            static const char hex[]="0123456789abcdef";
            for (unsigned i=0;i<8;++i) {
                tag[2*i]=hex[header[36+i]>>4];tag[2*i+1]=hex[header[36+i]&15];
            }
            tag[16]=0;
        }
    }
    struct version v={.cmd='2'};
    int ctl=open("/dev/nvidiactl",O_RDONLY);
    int known=ctl>=0 && ioctl(ctl,CHECK_VERSION,&v)==0 && v.reply==1 && memchr(v.string,0,sizeof(v.string));
    if (ctl>=0) close(ctl);
    printf("nvhw: RM %s tag-prefix %s\n",known?v.string:"unavailable",tag);
}
static int hardware_report(void) {
    identity_line();
    int fd=open("/dev/drivers/nvidia",O_RDONLY);
    if (fd<0) { puts("nvhw: blocked: NVIDIA control unavailable");return 1; }
    int phase=ioctl(fd,0xd040,0UL);
    int phase_error=phase<0?errno:0;
    printf("nvhw: lifecycle=%s(%d err%d)\n",phase==1?"probe/control-only":phase==0?"cold":"unavailable",phase,phase_error);
    int count=ioctl(fd,0xd001,0UL), target=-1, matches=0, unread=0;
    if (count<0 || count>256) { puts("nvhw: blocked: PCI inventory unavailable");close(fd);return 1; }
    for (int i=0;i<count;++i) {
        int id=ioctl(fd,0xd002,(unsigned long)i);
        if (id<0) ++unread;
        if ((uint32_t)id==UINT32_C(0x10de2504)) { target=i;++matches; }
    }
    printf("nvhw: PCI candidates=%d RTX3060=%d unread=%d\n",count,matches,unread);
    if (matches!=1 || unread) {
        puts("nvhw: blocked: target missing, ambiguous or unresolved PCI identity");
        close(fd);return 1;
    }
    int chip=ioctl(fd,0xd020,(unsigned long)target);
    int fw=ioctl(fd,0xd021,0UL);
    int state=ioctl(fd,0xd02d,(unsigned long)target);
    int state_error=state<0?errno:0;
    int res=ioctl(fd,0xd039,(unsigned long)target);
    int res_error=res<0?errno:0;
    if (chip>=0) printf("nvhw: 10de:2504 BOOT42=0x%x fw-files=%d\n",(unsigned)chip,fw);
    else printf("nvhw: 10de:2504 BOOT42=unavailable fw-files=%d\n",fw);
    printf("nvhw: adapter=%d(err%d) reserve=%s(%d err%d)\n",state,state_error,reservation_name(res),res,res_error);
    struct stat st;
    char node[32];
    snprintf(node,sizeof(node),"/dev/nvidia%d",target);
    int node_exists=stat(node,&st)==0;
    const char *blocked=chip!=0x176?"GA106 BOOT42 not confirmed":fw!=3?"both firmware files not verified":
        state!=1?"native adapter state not validated":res<0?"reservation report unavailable":
        res!=1?"software preattach reservation denied":phase==1?"full RM/GSP not started":
        !node_exists?"GPU endpoint not published":"full RM/GSP readiness not established by this report";
    printf("nvhw: endpoint=%s; blocked: %s\n",node_exists?"present (identity unverified)":"absent",blocked);
    puts(phase==1?"nvhw: full RM/GSP not started; IRQ/VRAM/render unverified":
                  "nvhw: actual NVIDIA IRQ/GSP/VRAM/render unverified");
    close(fd);
    // Report completion is success even when a stage is correctly reported blocked.
    return 0;
}
// Run the separate read-only report as a real Linux exec in a stock no-GPU
// integration guest. A missing target is the expected blocked outcome.
static int hardware_report_guest_check(void) {
    int report_pipe[2];
    CHECK(pipe(report_pipe)==0);
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        close(report_pipe[0]);
        if (dup2(report_pipe[1],STDOUT_FILENO)<0) _exit(126);
        close(report_pipe[1]);
        char *const args[]={"nvtest","--hardware-report",NULL};
        execv("/bin/nvtest",args);
        _exit(127);
    }
    CHECK(close(report_pipe[1])==0);
    char output[1024];
    size_t used=0;
    while (used<sizeof(output)-1) {
        ssize_t got=read(report_pipe[0],output+used,sizeof(output)-1-used);
        CHECK(got>=0);
        if (!got) break;
        used+=(size_t)got;
    }
    CHECK(used<sizeof(output)-1 && close(report_pipe[0])==0);
    output[used]=0;
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==1);
    CHECK(strstr(output,"nvhw: RM 620.73.04 tag-prefix ") &&
          strstr(output,"nvhw: lifecycle=probe/control-only(1 err0)") &&
          strstr(output,"nvhw: PCI candidates=0 RTX3060=0 unread=0") &&
          strstr(output,"nvhw: blocked: target missing, ambiguous or unresolved PCI identity"));
    // Separately read the public shipped header and verify the exact printed prefix.
    uint8_t header[68];
    int image=open("/lib/drivers/nvidia.drv",O_RDONLY);
    CHECK(image>=0 && read(image,header,sizeof(header))==(ssize_t)sizeof(header) &&
          close(image)==0 && !memcmp(header,"NEKOSYS1",8));
    char needle[48]="tag-prefix ";
    for (unsigned i=0;i<8;++i)
        CHECK(snprintf(needle+11+2*i,sizeof(needle)-11-2*i,"%02x",(unsigned)header[36+i])==2);
    CHECK(strstr(output,needle));
    fputs(output,stdout);
    puts("nvtest: actual hardware-report child verified blocked no-GPU stage");
    return 0;
}
#endif

// Actual pinned system-capability metadata, not capability grants or a
// synthetic /dev/nvidia-caps endpoint. Only integration profiles attempt namespace mutations.
#define CAPS "/proc/driver/nvidia/capabilities"
static int capability_metadata_checks(int control, int mutate) {
    static const struct { const char *relative; unsigned minor, mode; } caps[]={
        {"/mig/config",1,256},{"/mig/monitor",2,292},
        {"/fabric-imex-mgmt",4323,256},{"/profiler-device",4324,256},
        {"/profiler-context",4325,256},{"/trace-device",4326,256},
        {"/wpps-access",4327,256},{"/mncc-mgmt",4328,256}
    };
    CHECK(ioctl(control,0xd037,0UL)==1);
    if (mutate) {
        CHECK(ioctl(control,0xd044,0UL)==1);
        CHECK(ioctl(control,0xd044,~0UL)==-1 && errno==EBADF);
        // A live ordinary control file cannot become fixture capability authority.
        CHECK(ioctl(control,0xd044,(unsigned long)control+1)==1);
    }
    CHECK(ioctl(control,0xd037,(unsigned long)control+1)==-1 && errno==EBADF);
    CHECK(ioctl(control,0xd037,~0UL)==-1 && errno==EBADF);
    for (unsigned i=0;i<sizeof(caps)/sizeof(caps[0]);++i) {
        char path[128], expected[128], actual[128];
        CHECK(snprintf(path,sizeof(path),CAPS "%s",caps[i].relative)>0);
        int len=snprintf(expected,sizeof(expected),"DeviceFileMinor: %u\nDeviceFileMode: %u\nDeviceFileModify: 0\n",caps[i].minor,caps[i].mode);
        CHECK(len>0 && (size_t)len<sizeof(expected));
        int metadata=open(path,O_RDONLY);
        CHECK(metadata>=0 && read(metadata,actual,sizeof(actual))==len &&
              !memcmp(actual,expected,(size_t)len) && read(metadata,actual,1)==0);
        CHECK(ioctl(control,0xd037,(unsigned long)metadata+1)==0); // identity only, no grant
        if (mutate) {
            // Actual metadata File must not be minted as a capability. Its fd
            // and offset remain intact after the kernel-owned fixture.
            CHECK(ioctl(control,0xd044,(unsigned long)metadata+1)==1);
            CHECK(ioctl(control,0xd037,(unsigned long)metadata+1)==0 &&
                  lseek(metadata,0,SEEK_CUR)==len);
            CHECK(open(path,O_WRONLY)==-1);
            CHECK(open(path,O_RDWR|O_TRUNC)==-1);
            CHECK(write(metadata,"x",1)==-1);
            CHECK(truncate(path,0)==-1 && ftruncate(metadata,0)==-1);
            // chmod is a Linux-layer no-op in this ABI. It must not create a
            // grant, relax protection, or alter the actual immutable payload.
            (void)chmod(path,0777);
            CHECK(open(path,O_RDWR)==-1);
            CHECK(lseek(metadata,0,SEEK_SET)==0 && read(metadata,actual,sizeof(actual))==len &&
                  !memcmp(actual,expected,(size_t)len));
        }
        int alias=dup(metadata);
        CHECK(alias>=0 && close(metadata)==0 && ioctl(control,0xd037,(unsigned long)metadata+1)==-1 &&
              errno==EBADF && ioctl(control,0xd037,(unsigned long)alias+1)==0);
        CHECK(close(alias)==0);
        if (mutate) CHECK(ioctl(control,0xd044,(unsigned long)alias+1)==-1 && errno==EBADF);
    }
    CHECK(open("/dev/nvidia-caps",O_RDONLY)==-1 && errno==ENOENT);
    if (mutate) {
        // Verify ownership blocks canonical and aliased namespace edits, and
        // unrelated /proc files remain ordinary writable VFS nodes.
        const char *sibling="/proc/neko-nv-namespace-test";
        const char *temp="/proc/neko-nv-namespace-test/probe";
        const char *renamed="/proc/neko-nv-namespace-test/renamed";
        CHECK(mkdir(sibling,0700)==0);
        int file=open(temp,O_CREAT|O_EXCL|O_RDWR,0600);
        CHECK(file>=0 && write(file,"ordinary",8)==8 && close(file)==0);
        CHECK(rename(temp,renamed)==0);
        CHECK(mkdir(CAPS "/new-dir",0700)==-1);
        CHECK(open(CAPS "/new-file",O_CREAT|O_EXCL|O_RDWR,0600)==-1);
        CHECK(unlink(CAPS "/mig/./config")==-1);
        CHECK(unlink(CAPS "//mig/config")==-1);
        CHECK(unlink(CAPS "/mig/config")==-1 && rmdir(CAPS "/mig")==-1);
        CHECK(rename(CAPS "/mig/config",temp)==-1);
        CHECK(rename(CAPS,temp)==-1);
        CHECK(rename("/proc/driver/nvidia",temp)==-1 && rename("/proc/driver",temp)==-1);
        CHECK(rename(renamed,CAPS "/mig/config")==-1);
        CHECK(rename(renamed,CAPS "/new-file")==-1);
        file=open(renamed,O_RDONLY);
        char bytes[8];
        CHECK(file>=0 && ioctl(control,0xd037,(unsigned long)file+1)==-1 && errno==EBADF &&
              ioctl(control,0xd044,(unsigned long)file+1)==1 &&
              read(file,bytes,sizeof(bytes))==8 && !memcmp(bytes,"ordinary",8) && close(file)==0);
        CHECK(unlink(renamed)==0 && rmdir(sibling)==0);
        CHECK(ioctl(control,0xd037,0UL)==1); // exact metadata still intact after denied edits
        puts("nvtest: immutable capability metadata namespace verified; no grant");
    }
    return 0;
}
#undef CAPS

// Exact integration-only private-user-page lease diagnostic. Only our own
// pages are touched, and the kernel returns status, never PFNs or contents.
enum { PIN_PAGE=4096 };
static volatile uint8_t *pin_pages(void) {
    volatile uint8_t *p=mmap(NULL,3*PIN_PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (p==MAP_FAILED) return p;
    p[PIN_PAGE-1]=0x5a;p[PIN_PAGE]=0xa5; // third page deliberately untouched
    if (mprotect((void*)(p+PIN_PAGE),PIN_PAGE,PROT_READ)<0) {
        munmap((void*)p,3*PIN_PAGE);return MAP_FAILED;
    }
    return p;
}
static int pin_retire_exec(void) {
    int fd=open("/dev/drivers/nvidia",O_RDONLY);
    if (fd<0) return 1;
    int done=ioctl(fd,0xd043,3UL)==1;
    close(fd);
    return done?0:1;
}
#define PIN_CHECK(expr) do { if(!(expr)) { printf("nvtest pin line %d: %s (errno %d)\n",__LINE__,#expr,errno);goto cleanup; } } while(0)
static int pin_lifecycle_checks(int control) {
    int ok=0,first_mapped=0,second_mapped=0,shared=-1;
    volatile uint8_t *p=pin_pages();
    void *shared_map=MAP_FAILED;
    PIN_CHECK(p!=MAP_FAILED);
    first_mapped=second_mapped=1;
    PIN_CHECK(ioctl(control,0xd042,(void*)p)==1 && p[PIN_PAGE-1]==0x6d && p[PIN_PAGE]==0xa5);
    PIN_CHECK(mprotect((void*)p,PIN_PAGE,PROT_READ)==0 && ioctl(control,0xd043,5UL)==1 &&
              mprotect((void*)p,PIN_PAGE,PROT_READ|PROT_WRITE)==0);
    pid_t child=fork();
    PIN_CHECK(child>=0);
    if (!child) {
        if (ioctl(control,0xd043,2UL)!=1 || p[PIN_PAGE-1]!=0x6d) _exit(1);
        p[PIN_PAGE-1]=0x77;
        _exit(p[PIN_PAGE-1]==0x77?0:1);
    }
    int status;
    PIN_CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0 && p[PIN_PAGE-1]==0x6d);
    PIN_CHECK(munmap((void*)p,PIN_PAGE)==0);
    first_mapped=0;
    void *again=mmap((void*)p,PIN_PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0);
    if (again!=MAP_FAILED) {
        PIN_CHECK(again==(void*)p);
        first_mapped=1;
        PIN_CHECK(p[0]==0 && p[PIN_PAGE-1]==0);
    }
    PIN_CHECK(ioctl(control,0xd043,1UL)==1);
    if (first_mapped) {
        PIN_CHECK(p[0]==0 && p[PIN_PAGE-1]==0 && munmap((void*)p,PIN_PAGE)==0);
        first_mapped=0;
    }
    PIN_CHECK(munmap((void*)(p+PIN_PAGE),2*PIN_PAGE)==0);second_mapped=0;
    // Actual child exit retires its owner; parent sees only last-ref release.
    child=fork();PIN_CHECK(child>=0);
    if (!child) {
        volatile uint8_t *other=pin_pages();
        _exit(other!=MAP_FAILED && ioctl(control,0xd042,(void*)other)==1 && other[PIN_PAGE-1]==0x6d ? 0:1);
    }
    PIN_CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    PIN_CHECK(ioctl(control,0xd043,3UL)==1);
    // Exec on the same PID retires the old address space, not the newly loaded image.
    child=fork();PIN_CHECK(child>=0);
    if (!child) {
        volatile uint8_t *other=pin_pages();
        if (other==MAP_FAILED || ioctl(control,0xd042,(void*)other)!=1) _exit(126);
        char *const args[]={"nvtest","--pin-retire-exec",NULL};
        execv("/bin/nvtest",args);
        _exit(127);
    }
    PIN_CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    // Native shared objects cannot enter the private-anonymous lease path.
    shared=memfd_create("native-pin-shared-fixture",0);
    PIN_CHECK(shared>=0 && ftruncate(shared,PIN_PAGE)==0);
    shared_map=mmap(NULL,PIN_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,shared,0);
    PIN_CHECK(shared_map!=MAP_FAILED && ioctl(control,0xd043,6UL)==1);
    PIN_CHECK(ioctl(control,0xd043,~0UL)==-1 && errno==EINVAL);
    PIN_CHECK(ioctl(control,0xd043,4UL)==1);
    puts("nvtest: native private user pin permissions, fork/unmap/exit/exec and shared denial verified");
    ok=1;
cleanup:
    if (!ok) (void)ioctl(control,0xd043,4UL);
    if (shared_map!=MAP_FAILED) munmap(shared_map,PIN_PAGE);
    if (shared>=0) close(shared);
    if (first_mapped) munmap((void*)p,PIN_PAGE);
    if (second_mapped) munmap((void*)(p+PIN_PAGE),2*PIN_PAGE);
    return ok ? 0:1;
}
#undef PIN_CHECK

// The signed synchronous OS user-page ABI diagnostic owns no GPU and
// returns only status. Exercise only our own private/shared mapping and
// its exact just-unmapped range, never a foreign VA or a raw token/PFN.
static int vendor_pin_abi_checks(int control) {
    volatile uint8_t *p=mmap(NULL,PIN_PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    volatile uint8_t *shared=MAP_FAILED;
    int fd=-1,ok=0;
    const char *step="own private page";
#define ABI_PIN_CHECK(expr,stage) do { step=(stage); if (!(expr)) goto done; } while(0)
    ABI_PIN_CHECK(p!=MAP_FAILED && !((uintptr_t)p&(PIN_PAGE-1)),"map own private page");
    unsigned long va=(unsigned long)(uintptr_t)p;
    p[0]=0x36;p[PIN_PAGE-1]=0x9c;
    ABI_PIN_CHECK(ioctl(control,0xd051,va)==1 && p[0]==0x36 && p[PIN_PAGE-1]==0x9c,
                  "synchronous current private RW pin and release");
    ABI_PIN_CHECK(ioctl(control,0xd051,va|3UL)==-1 && errno==EINVAL &&
                  ioctl(control,0xd051,0UL)==-1 && errno==EINVAL,"invalid mode and zero address");
    ABI_PIN_CHECK(mprotect((void*)p,PIN_PAGE,PROT_READ)==0,"protect own page read-only");
    ABI_PIN_CHECK(ioctl(control,0xd051,va|1UL)==1 && p[0]==0x36 && p[PIN_PAGE-1]==0x9c,
                  "read-only pin accepted, write pin denied inside native fixture");
    ABI_PIN_CHECK(mprotect((void*)p,PIN_PAGE,PROT_READ|PROT_WRITE)==0,"restore own page permissions");
    p[PIN_PAGE-1]=0x47;
    ABI_PIN_CHECK(ioctl(control,0xd051,va)==1 && p[PIN_PAGE-1]==0x47,"fresh repeat after exact release");

    fd=memfd_create("vendor-pin-own-shared-denial",MFD_CLOEXEC);
    ABI_PIN_CHECK(fd>=0 && ftruncate(fd,PIN_PAGE)==0,"create own separate shared backing");
    shared=mmap(NULL,PIN_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    ABI_PIN_CHECK(shared!=MAP_FAILED,"map own shared page");
    shared[0]=0x28;
    ABI_PIN_CHECK(ioctl(control,0xd051,(unsigned long)(uintptr_t)shared|2UL)==1 && shared[0]==0x28,
                  "shared backing denied and unchanged");
    ABI_PIN_CHECK(munmap((void*)p,PIN_PAGE)==0,"unmap our private page");p=MAP_FAILED;
    ABI_PIN_CHECK(ioctl(control,0xd051,va|2UL)==1,"just-unmapped own range denied");
    ok=1;
done:
    if (shared!=MAP_FAILED && munmap((void*)shared,PIN_PAGE)<0) ok=0;
    if (fd>=0) close(fd);
    if (p!=MAP_FAILED && munmap((void*)p,PIN_PAGE)<0) ok=0;
    if (!ok) printf("nvtest: synchronous native CPU pin fixture: %s (errno %d)\n",step,errno);
    else puts("nvtest: synchronous native CPU pin ABI verified own RW/RO and shared/unmapped denial; no DMA");
#undef ABI_PIN_CHECK
    return ok?0:1;
}

// Exact descriptor-generation fixture. The kernel creates only its own
// harmless /dev/null Files; no descriptor here carries RM/capability authority.
static int fixture_node_is(int fd,const char *path) {
    struct stat actual,expected;
    return fstat(fd,&actual)==0 && stat(path,&expected)==0 &&
           S_ISCHR(actual.st_mode) && S_ISCHR(expected.st_mode) &&
           actual.st_dev==expected.st_dev && actual.st_ino==expected.st_ino;
}
static int normal_null_fd(int fd,int flags) {
    char byte=0;
    return fcntl(fd,F_GETFD)==flags && fixture_node_is(fd,"/dev/null") &&
           (fcntl(fd,F_GETFL)&O_ACCMODE)==O_RDONLY && read(fd,&byte,1)==0;
}
static int closed_fd(int fd) {
    return fcntl(fd,F_GETFD)==-1 && errno==EBADF;
}
static int fd_pair(int control,int *normal,int *clo) {
    int packed=ioctl(control,0xd048,0UL);
    if (packed<0 || (unsigned)packed>>16) return 0;
    *normal=packed&255;*clo=(packed>>8)&255;
    return *normal>=3 && *normal<64 && *clo>=3 && *clo<64 && *normal!=*clo &&
           *normal!=control && *clo!=control &&
           normal_null_fd(*normal,0) && normal_null_fd(*clo,FD_CLOEXEC);
}
static int parse_fixture_fd(const char *arg) {
    if (!arg || !*arg) return -1;
    unsigned n=0;
    for (;*arg;++arg) {
        if (*arg<'0'||*arg>'9' || n>6) return -1;
        n=n*10+(unsigned)(*arg-'0');
    }
    return n>=3 && n<64 ? (int)n:-1;
}
static int fd_fixture_after_exec(char **argv) {
    // No open between exec and the retired-slot check: an unrelated file
    // must not hide whether the real CLOEXEC slot disappeared.
    int control=parse_fixture_fd(argv[2]),normal=parse_fixture_fd(argv[3]),clo=parse_fixture_fd(argv[4]);
    CHECK(control>=0 && normal>=0 && clo>=0 && normal!=clo && control!=normal && control!=clo);
    // Even a malformed direct invocation may not send a diagnostic ioctl
    // or perform a read on an arbitrary supplied descriptor.
    CHECK(fcntl(control,F_GETFD)==0 && fixture_node_is(control,"/dev/drivers/nvidia") &&
          normal_null_fd(normal,0) && closed_fd(clo));
    CHECK(ioctl(control,0xd048,3UL)==1); // kernel checks new image, stale exact refs, and closes only its own survivor
    CHECK(closed_fd(normal) && closed_fd(clo) && fcntl(control,F_GETFD)==0);
    puts("nvtest: native FD fixture retained same subject across exec; CLOEXEC retired and stale identity denied");
    return 0;
}
// Only the signed integration diagnostic compares opener/actor relations.
// The exec helper accepts known readable control Files, not arbitrary fds,
// and never exposes a kernel identity or uses a relation as authorization.
static int principal_fd_is(int fd,const char *path) {
    return fd>=3 && fd<64 && fcntl(fd,F_GETFD)==0 &&
           (fcntl(fd,F_GETFL)&O_ACCMODE)==O_RDONLY && fixture_node_is(fd,path);
}
static int principal_after_exec(char **argv) {
    int control=parse_fixture_fd(argv[2]), inherited=parse_fixture_fd(argv[3]);
    int own=parse_fixture_fd(argv[4]);
    CHECK(control>=0 && inherited>=0 && own>=0 &&
          control!=inherited && control!=own && inherited!=own);
    CHECK(principal_fd_is(control,"/dev/drivers/nvidia") &&
          principal_fd_is(inherited,"/dev/nvidiactl") && principal_fd_is(own,"/dev/nvidiactl"));
    CHECK(ioctl(control,0xd05c,(unsigned long)inherited)==3 &&
          ioctl(control,0xd05c,(unsigned long)own)==2);
    // The typed own File retains its historical PID token across image
    // replacement. It neither makes the opener the current image nor
    // confers authority on the inherited File.
    pid_t mine=getpid();
    CHECK(ioctl(control,0xd031,PID_ARG(1,own))==mine);
    CHECK(ioctl(control,0xd031,PID_ARG(0,own))==-1 && errno==EBUSY);
    int fresh=open("/dev/nvidiactl",O_RDONLY);
    CHECK(fresh>=0 && principal_fd_is(fresh,"/dev/nvidiactl") &&
          ioctl(control,0xd05c,(unsigned long)fresh)==1);
    CHECK(ioctl(control,0xd031,PID_ARG(1,fresh))==-1 && errno==ENOENT);
    CHECK(ioctl(control,0xd031,PID_ARG(2,own))==0);
    CHECK(ioctl(control,0xd031,PID_ARG(1,own))==-1 && errno==ENOENT);
    CHECK(ioctl(control,0xd05c,(unsigned long)own)==2 &&
          ioctl(control,0xd05c,(unsigned long)inherited)==3);
    CHECK(close(fresh)==0 && close(own)==0 && close(inherited)==0);
    return 0;
}
static int principal_checks(int control) {
    // All descriptors involved belong to this ordinary test process.
    int parent=open("/dev/nvidiactl",O_RDONLY);
    CHECK(principal_fd_is(control,"/dev/drivers/nvidia") &&
          principal_fd_is(parent,"/dev/nvidiactl"));
    int alias=dup(parent);
    CHECK(alias>=0 && principal_fd_is(alias,"/dev/nvidiactl") &&
          ioctl(control,0xd05c,(unsigned long)parent)==1 &&
          ioctl(control,0xd05c,(unsigned long)alias)==1);
    CHECK(ioctl(control,0xd05c,(unsigned long)control)==-1 && errno==EBADF);
    CHECK(ioctl(control,0xd05c,~0UL)==-1 && errno==EBADF);
    int write_only=open("/dev/nvidiactl",O_WRONLY);
    CHECK(write_only>=0 && ioctl(control,0xd05c,(unsigned long)write_only)==-1 && errno==EBADF);
    CHECK(close(write_only)==0 && closed_fd(write_only));
    CHECK(ioctl(control,0xd05c,(unsigned long)write_only)==-1 && errno==EBADF);
    CHECK(ioctl(control,0xd031,PID_ARG(1,parent))==-1 && errno==ENOENT);
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        if (ioctl(control,0xd05c,(unsigned long)parent)!=3 ||
            ioctl(control,0xd05c,(unsigned long)alias)!=3) _exit(120);
        if (close(parent)!=0) _exit(121);
        int own=open("/dev/nvidiactl",O_RDONLY);
        if (!principal_fd_is(own,"/dev/nvidiactl") ||
            ioctl(control,0xd05c,(unsigned long)own)!=1 ||
            ioctl(control,0xd031,PID_ARG(0,own))!=getpid()) _exit(122);
        char *const bad[]={"motd",NULL};
        if (execv("/etc/motd",bad)!=-1 || errno!=ENOEXEC ||
            ioctl(control,0xd05c,(unsigned long)own)!=1 ||
            ioctl(control,0xd05c,(unsigned long)alias)!=3 ||
            ioctl(control,0xd031,PID_ARG(1,own))!=getpid()) _exit(123);
        char c_text[16],a_text[16],o_text[16];
        snprintf(c_text,sizeof(c_text),"%d",control);
        snprintf(a_text,sizeof(a_text),"%d",alias);
        snprintf(o_text,sizeof(o_text),"%d",own);
        char *const args[]={"nvtest","--principal-exec",c_text,a_text,o_text,NULL};
        execv("/bin/nvtest",args); _exit(124);
    }
    int status;
    int waited=waitpid(child,&status,0)==child && WIFEXITED(status);
    if (waited && WEXITSTATUS(status)) printf("nvtest: opener fixture child status %d\n",WEXITSTATUS(status));
    int unchanged=ioctl(control,0xd05c,(unsigned long)parent)==1 &&
                  ioctl(control,0xd05c,(unsigned long)alias)==1 &&
                  ioctl(control,0xd031,PID_ARG(1,parent))==-1 && errno==ENOENT;
    int closed_alias=close(alias)==0,closed_parent=close(parent)==0;
    CHECK(waited && WEXITSTATUS(status)==0 && unchanged && closed_alias && closed_parent);
    puts("nvtest: exact control opener subject/image across dup, fork, failed and successful exec verified; no authority");
    return 0;
}
static int fd_lifecycle_checks(int control) {
    CHECK(ioctl(control,0xd047,0UL)==1);
    CHECK(ioctl(control,0xd047,1UL)==-1 && errno==EINVAL);
    CHECK(ioctl(control,0xd048,6UL)==-1 && errno==EINVAL);

    int normal,clo;
    // The same File is genuinely republished into the same target slot;
    // numeric identity and same File must not revive the old generation.
    CHECK(fd_pair(control,&normal,&clo));
    CHECK(dup3(normal,clo,O_CLOEXEC)==clo && normal_null_fd(normal,0) && normal_null_fd(clo,FD_CLOEXEC));
    CHECK(ioctl(control,0xd048,5UL)==1 && closed_fd(normal) && closed_fd(clo));

    // Origin cancellation skips a genuinely reused slot with a different File.
    CHECK(fd_pair(control,&normal,&clo));
    CHECK(close(clo)==0 && closed_fd(clo));
    int replacement=open("/dev/null",O_RDONLY|O_CLOEXEC);
    CHECK(replacement==clo && normal_null_fd(replacement,FD_CLOEXEC));
    CHECK(ioctl(control,0xd048,4UL)==1 && closed_fd(normal) &&
          normal_null_fd(replacement,FD_CLOEXEC) && close(replacement)==0);

    // The origin process below completes fork/failed-exec/successful-exec in
    // one actual lease cycle. The outer nvtest can continue all other tests.
    pid_t origin=fork();
    CHECK(origin>=0);
    if (!origin) {
        if (!fd_pair(control,&normal,&clo) || fcntl(control,F_GETFD)!=0) _exit(120);
        pid_t child=fork();
        if (child<0) _exit(121);
        if (!child) {
            int ok=normal_null_fd(normal,0) && normal_null_fd(clo,FD_CLOEXEC) &&
                   ioctl(control,0xd048,1UL)==1 && normal_null_fd(normal,0) && normal_null_fd(clo,FD_CLOEXEC);
            _exit(ok?0:122);
        }
        int status;
        if (waitpid(child,&status,0)!=child || !WIFEXITED(status) || WEXITSTATUS(status)!=0 ||
            ioctl(control,0xd048,2UL)!=1 || !normal_null_fd(normal,0) || !normal_null_fd(clo,FD_CLOEXEC))
            _exit(123);
        // A known ordinary text file is rejected by the ELF loader; this
        // deliberately never invokes a shell or attempts to execute a driver.
        char *const bad[]={"motd",NULL};
        if (execv("/etc/motd",bad)!=-1 || errno!=ENOEXEC ||
            ioctl(control,0xd048,2UL)!=1 || !normal_null_fd(normal,0) || !normal_null_fd(clo,FD_CLOEXEC))
            _exit(124);
        char c_text[16],n_text[16],x_text[16]; // full signed int strings, including NUL
        snprintf(c_text,sizeof(c_text),"%d",control);
        snprintf(n_text,sizeof(n_text),"%d",normal);
        snprintf(x_text,sizeof(x_text),"%d",clo);
        char *const args[]={"nvtest","--fd-fixture-exec",c_text,n_text,x_text,NULL};
        execv("/bin/nvtest",args); _exit(125);
    }
    int status;
    CHECK(waitpid(origin,&status,0)==origin && WIFEXITED(status));
    if (WEXITSTATUS(status)) printf("nvtest: FD fixture origin child status %d\n",WEXITSTATUS(status));
    CHECK(WEXITSTATUS(status)==0 && fcntl(control,F_GETFD)==0);
    puts("nvtest: native FD same-File reuse, fork, failed exec, CLOEXEC and stale close verified; no grant");
    return 0;
}

// The kernel reserves two ordinary read-only /dev/null Files in the
// *current* test process. Before requesting them, measure both free slots
// by opening and closing only our own harmless Files. Never use arbitrary
// descriptor numbers or transfer a capability-bearing File.
static int reservation_begin(int control,int *a,int *b) {
    int x=open("/dev/null",O_RDONLY|O_CLOEXEC);
    int y=open("/dev/null",O_RDONLY|O_CLOEXEC);
    int ok=x>=3 && x<64 && y>=3 && y<64 && x!=y && x!=control && y!=control &&
           normal_null_fd(x,FD_CLOEXEC) && normal_null_fd(y,FD_CLOEXEC);
    if (x>=0 && close(x)<0) ok=0;
    if (y>=0 && close(y)<0) ok=0;
    if (!ok) return 0;
    int packed=ioctl(control,0xd050,0UL);
    if (packed<0) return 0;
    if ((unsigned)packed>>16 || (packed&255)!=x || ((packed>>8)&255)!=y) {
        (void)ioctl(control,0xd050,3UL); // drop only this kernel-created fixture
        return 0;
    }
    *a=x;*b=y;
    return 1;
}

static int reservation_invisible(int fd) {
    char byte=0;
    return closed_fd(fd) && read(fd,&byte,1)==-1 && errno==EBADF &&
           close(fd)==-1 && errno==EBADF;
}

static int reservation_after_exec(char **argv) {
    int control=parse_fixture_fd(argv[2]),a=parse_fixture_fd(argv[3]),b=parse_fixture_fd(argv[4]);
    CHECK(control>=0 && a>=0 && b>=0 && a!=b && a!=control && b!=control);
    CHECK(fcntl(control,F_GETFD)==0 && fixture_node_is(control,"/dev/drivers/nvidia"));
    // Only inspect our own actually returned new Files, not numbers from
    // caller arguments. Successful opens at both old slots prove the real
    // exec released the pending slots.
    int x=open("/dev/null",O_RDONLY|O_CLOEXEC),y=open("/dev/null",O_RDONLY|O_CLOEXEC);
    CHECK(x==a && y==b && normal_null_fd(x,FD_CLOEXEC) && normal_null_fd(y,FD_CLOEXEC));
    CHECK(ioctl(control,0xd050,5UL)==1); // actual stale-image token cannot commit or close reused Files
    CHECK(normal_null_fd(x,FD_CLOEXEC) && normal_null_fd(y,FD_CLOEXEC) &&
          close(x)==0 && close(y)==0 && ioctl(control,0xd050,4UL)==1);
    puts("nvtest: ordinary pending FD reservation canceled by exec; stale token denied and newly opened Files intact");
    return 0;
}

static int reservation_checks(int control) {
    CHECK(ioctl(control,0xd050,6UL)==-1 && errno==EINVAL);
    CHECK(ioctl(control,0xd050,4UL)==1);
    int a,b;
    CHECK(reservation_begin(control,&a,&b));
    CHECK(ioctl(control,0xd050,1UL)==1 && reservation_invisible(a) && reservation_invisible(b));
    int ordinary=open("/dev/null",O_RDONLY|O_CLOEXEC);
    CHECK(ordinary>=0 && ordinary!=a && ordinary!=b && normal_null_fd(ordinary,FD_CLOEXEC));
    // Pinned musl dup2 retries native EBUSY indefinitely. Here we require
    // the single native result while the same test owns a pending slot.
    CHECK(syscall(SYS_dup2,ordinary,a)==-1 && errno==EBUSY && normal_null_fd(ordinary,FD_CLOEXEC));
    CHECK(close(ordinary)==0);

    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        if (ioctl(control,0xd050,4UL)!=1 || !closed_fd(a) || !closed_fd(b)) _exit(125);
        int x=open("/dev/null",O_RDONLY|O_CLOEXEC),y=open("/dev/null",O_RDONLY|O_CLOEXEC);
        int ok=x==a && y==b && normal_null_fd(x,FD_CLOEXEC) && normal_null_fd(y,FD_CLOEXEC) &&
               close(x)==0 && close(y)==0;
        _exit(ok?0:126);
    }
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
    CHECK(ioctl(control,0xd050,1UL)==1 && closed_fd(a) && closed_fd(b));
    CHECK(ioctl(control,0xd050,2UL)==1 && normal_null_fd(a,FD_CLOEXEC) && normal_null_fd(b,FD_CLOEXEC));
    CHECK(close(a)==0 && close(b)==0 && ioctl(control,0xd050,4UL)==1);

    CHECK(reservation_begin(control,&a,&b));
    CHECK(ioctl(control,0xd050,3UL)==1 && ioctl(control,0xd050,4UL)==1);
    int x=open("/dev/null",O_RDONLY|O_CLOEXEC),y=open("/dev/null",O_RDONLY|O_CLOEXEC);
    CHECK(x==a && y==b && normal_null_fd(x,FD_CLOEXEC) && normal_null_fd(y,FD_CLOEXEC) &&
          close(x)==0 && close(y)==0);

    pid_t origin=fork();
    CHECK(origin>=0);
    if (!origin) {
        if (!reservation_begin(control,&a,&b) || ioctl(control,0xd050,1UL)!=1 ||
            fcntl(control,F_GETFD)!=0) _exit(127);
        char c_text[16],a_text[16],b_text[16];
        snprintf(c_text,sizeof(c_text),"%d",control);
        snprintf(a_text,sizeof(a_text),"%d",a);
        snprintf(b_text,sizeof(b_text),"%d",b);
        char *const args[]={"nvtest","--fd-reservation-exec",c_text,a_text,b_text,NULL};
        execv("/bin/nvtest",args);_exit(128);
    }
    CHECK(waitpid(origin,&status,0)==origin && WIFEXITED(status) && WEXITSTATUS(status)==0);
    CHECK(ioctl(control,0xd050,4UL)==1 && fcntl(control,F_GETFD)==0);
    puts("nvtest: ordinary reserved FD batch invisible until commit; fork, abort and exec verified; no grant");
    return 0;
}

// The actual own version-only control File is not an event channel.
// No implicit readiness or epoll capability until a real per-open
// GPU event provider is present. This fixture is integration-only.
static int version_only_readiness(int ctl) {
    struct pollfd p={ctl,POLLIN|POLLOUT,0};
    CHECK(poll(&p,1,0)==0 && p.revents==0);
    struct timespec before,after;
    CHECK(clock_gettime(CLOCK_MONOTONIC,&before)==0);
    CHECK(poll(&p,1,40)==0 && p.revents==0);
    CHECK(clock_gettime(CLOCK_MONOTONIC,&after)==0);
    long elapsed=(after.tv_sec-before.tv_sec)*1000+(after.tv_nsec-before.tv_nsec)/1000000;
    CHECK(elapsed>=30 && elapsed<1000);
    int ep=epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep>=0);
    struct epoll_event wanted={.events=EPOLLIN|EPOLLOUT,.data.u64=1};
    int denied=epoll_ctl(ep,EPOLL_CTL_ADD,ctl,&wanted)==-1 && errno==EPERM;
    CHECK(close(ep)==0 && denied);
    puts("nvtest: actual version-only control File has no implicit poll readiness or epoll events");
    return 0;
}

// Count only slots belonging to this process, without reading any File
// contents or making assumptions about inherited standard descriptors.
static int own_fd_count(unsigned capacity) {
    int count=0;
    for (unsigned i=0;i<capacity;++i) {
        if (fcntl((int)i,F_GETFD)>=0) ++count;
        else if (errno!=EBADF) return -1;
    }
    return count;
}

// Ordinary, single-threaded own FD-table capacity check. The existing
// named version-only Files stay live throughout. Only our /dev/null
// fillers and newly opened File are closed, including on failure.
static int named_control_fd_exhaustion(int control,int original,int independent) {
    enum { kCapacity=64 }; // actual native RLIMIT_NOFILE / kMaxFiles
    struct rlimit limit;
    CHECK(getrlimit(RLIMIT_NOFILE,&limit)==0 &&
          limit.rlim_cur==kCapacity && limit.rlim_max==kCapacity);
    int before=own_fd_count(kCapacity);
    CHECK(before>=3 && before<kCapacity && fcntl(control,F_GETFD)>=0 &&
          fcntl(original,F_GETFD)>=0 && fcntl(independent,F_GETFD)>=0);
    CHECK(ioctl(control,0xd052,0UL)==1 && ioctl(control,0xd058,0UL)==1);
    int fillers[kCapacity],used=0,fresh=-1,ok=1;
#define OWNER_REQUIRE(expr) do { if (!(expr)) { \
    printf("nvtest line %d: %s (errno %d)\n",__LINE__,#expr,errno); \
    ok=0;goto cleanup; } } while (0)
    while (used<kCapacity-before) {
        int part=open("/dev/null",O_RDONLY|O_CLOEXEC);
        OWNER_REQUIRE(part>=0);
        fillers[used++]=part;
        OWNER_REQUIRE(part<kCapacity);
    }
    OWNER_REQUIRE(own_fd_count(kCapacity)==kCapacity);
    fresh=open("/dev/nvidiactl",O_RDONLY|O_CLOEXEC);
    OWNER_REQUIRE(fresh==-1 && errno==EMFILE);
    // The failed publication must not consume or close any existing slot.
    OWNER_REQUIRE(own_fd_count(kCapacity)==kCapacity && used>0);
    int released=fillers[used-1];
    OWNER_REQUIRE(close(released)==0);
    --used;
    OWNER_REQUIRE(own_fd_count(kCapacity)==kCapacity-1);
    fresh=open("/dev/nvidiactl",O_RDONLY|O_CLOEXEC);
    OWNER_REQUIRE(fresh==released && own_fd_count(kCapacity)==kCapacity);
    OWNER_REQUIRE(ioctl(control,0xd02f,(unsigned long)fresh)==0 &&
                  ioctl(control,0xd031,PID_ARG(1,fresh))==-1 && errno==ENOENT);
    struct version query={.cmd='2'};
    OWNER_REQUIRE(ioctl(fresh,CHECK_VERSION,&query)==0 && query.reply==1 &&
                  !strcmp(query.string,"620.73.04") &&
                  ioctl(control,0xd02f,(unsigned long)fresh)==1);
    // d052 checks a genuine held named File/alias/weak watch, not a live
    // global count. d058 is the completed old private startup fixture.
    OWNER_REQUIRE(ioctl(control,0xd052,0UL)==1 && ioctl(control,0xd058,0UL)==1);
    OWNER_REQUIRE(ioctl(control,0xd02f,(unsigned long)original)==3 &&
                  ioctl(control,0xd02f,(unsigned long)independent)==0);
cleanup:
    if (fresh>=0 && close(fresh)!=0) ok=0;
    while (used>0) if (close(fillers[--used])!=0) ok=0;
    if (own_fd_count(kCapacity)!=before || fcntl(control,F_GETFD)<0 ||
        fcntl(original,F_GETFD)<0 || fcntl(independent,F_GETFD)<0) ok=0;
#undef OWNER_REQUIRE
    if (!ok) return 1;
    puts("nvtest: actual named control File EMFILE rollback, fresh open and historical fixture verified; no RM client");
    return 0;
}

// These private integration-only views are ordinary anonymous RAM Files.
// No user-selected backing, device memory, or NVIDIA RM mmap is involved.
enum { VIEW_PAGE=4096, VIEW_SOURCE=3*VIEW_PAGE, VIEW_CAPACITY=64 };
static int ram_view_reservation_check(int control,int before) {
    int filler[VIEW_CAPACITY],used=0,ok=1;
    while (used<VIEW_CAPACITY-before-3) {
        int fd=open("/dev/null",O_RDONLY|O_CLOEXEC);
        if (fd<0) { ok=0;break; }
        filler[used++]=fd;
    }
    if (ok) {
        // Three free slots cannot hold the actual four-File publication.
        // No partial result or hidden live slot is acceptable.
        ok=own_fd_count(VIEW_CAPACITY)==VIEW_CAPACITY-3 &&
           ioctl(control,0xd05b,0UL)==-1 && errno==EMFILE &&
           own_fd_count(VIEW_CAPACITY)==VIEW_CAPACITY-3;
        for (int i=0;i<used;++i) if (fcntl(filler[i],F_GETFD)!=FD_CLOEXEC) ok=0;
    }
    while (used) if (close(filler[--used])!=0) ok=0;
    return ok && own_fd_count(VIEW_CAPACITY)==before;
}
static int ram_view_map_denied(int fd,size_t length,int prot,int flags,off_t offset,int error) {
    void *p=mmap(NULL,length,prot,flags,fd,offset);
    if (p==MAP_FAILED) return errno==error;
    // Unexpected success is failure, but clean up the actual own mapping.
    (void)munmap(p,length);
    return 0;
}
static int ram_view_fd(int fd,int access,int backing) {
    struct stat st;
    return fcntl(fd,F_GETFD)==0 && (fcntl(fd,F_GETFL)&O_ACCMODE)==access &&
           fstat(fd,&st)==0 && (backing ? S_ISREG(st.st_mode) && st.st_size==VIEW_SOURCE :
                                                   S_ISCHR(st.st_mode));
}
static int ram_view_wait_byte(int fd,char expected) {
    struct pollfd p={.fd=fd,.events=POLLIN};
    char value=0;
    return poll(&p,1,3000)==1 && (p.revents&POLLIN) &&
           read(fd,&value,1)==1 && value==expected;
}
static int ram_view_inherited_shrink(int alias,int a,int b,uint8_t *view) {
    // At entry only this one frontend mapping remains. No direct backing
    // mapping (including source B) can account for the shrink refusal.
    int ready[2],gate[2];
    CHECK(pipe(ready)==0);
    if (pipe(gate)!=0) { close(ready[0]);close(ready[1]);return 1; }
    pid_t child=fork();
    if (!child) {
        close(ready[0]);close(gate[1]);
        // The inherited native map retains its own exact pair of Files
        // after every inherited fixture FD in this child is closed.
        if (close(alias)!=0 || close(a)!=0 || close(b)!=0 ||
            view[0]!=0x71 || view[VIEW_PAGE-1]!=0x72 ||
            write(ready[1],"R",1)!=1) _exit(120);
        close(ready[1]);
        if (!ram_view_wait_byte(gate[0],'G')) _exit(121);
        close(gate[0]);
        if (view[0]!=0x71 || view[VIEW_PAGE-1]!=0x72 ||
            munmap(view,VIEW_PAGE)!=0) _exit(122);
        _exit(0);
    }
    close(ready[1]);close(gate[0]);
    int ok=child>0 && ram_view_wait_byte(ready[0],'R');
    close(ready[0]);
    if (munmap(view,VIEW_PAGE)!=0) ok=0; // retire parent regardless
    // The child owns the sole remaining map; the parent's alias is an
    // ordinary open File, not a mapping lease.
    if (ok && !(ftruncate(a,VIEW_PAGE)==-1 && errno==EBUSY)) ok=0;
    if (ok && write(gate[1],"G",1)!=1) ok=0;
    close(gate[1]); // bounded child poll also exits on failure/HUP
    if (child>0) {
        int status;
        if (waitpid(child,&status,0)!=child || !WIFEXITED(status) || WEXITSTATUS(status)!=0) ok=0;
    }
    CHECK(ok);
    CHECK(ftruncate(a,VIEW_PAGE)==0);
    struct stat st;
    CHECK(fstat(a,&st)==0 && st.st_size==VIEW_PAGE &&
          ram_view_map_denied(alias,VIEW_PAGE,PROT_READ,MAP_SHARED,0,EINVAL));
    // Real growth covers the immutable view again; the removed ordinary
    // page is newly zeroed storage, not the old contents or another File.
    CHECK(ftruncate(a,2*VIEW_PAGE)==0);
    uint8_t *fresh=mmap(NULL,VIEW_PAGE,PROT_READ,MAP_SHARED,alias,0);
    CHECK(fresh!=MAP_FAILED);
    int zero=1;
    for (size_t i=0;i<VIEW_PAGE;++i) if (fresh[i]) zero=0;
    CHECK(munmap(fresh,VIEW_PAGE)==0 && zero && ftruncate(a,0)==0);
    return 0;
}
static int per_open_ram_checks(int control) {
    struct rlimit limit;
    CHECK(getrlimit(RLIMIT_NOFILE,&limit)==0 &&
          limit.rlim_cur==VIEW_CAPACITY && limit.rlim_max==VIEW_CAPACITY);
    int before=own_fd_count(VIEW_CAPACITY);
    CHECK(before>=3 && before<=VIEW_CAPACITY-7); // three fixture fds plus two pipe pairs
    CHECK(ioctl(control,0xd05b,1UL)==-1 && errno==EINVAL);
    CHECK(ram_view_reservation_check(control,before));

    // Observe only current test slot occupancy, before calling the
    // kernel's fixed own-object constructor. No arbitrary user fd input.
    int free_slot[VIEW_CAPACITY];
    for (int i=0;i<VIEW_CAPACITY;++i) {
        free_slot[i]=closed_fd(i);
        if (free_slot[i]) CHECK(i!=control);
    }
    int packed=ioctl(control,0xd05b,0UL);
    CHECK(packed>=0 && own_fd_count(VIEW_CAPACITY)==before+4);
    int returned[4];
    for (unsigned i=0;i<4;++i) {
        int fd=(int)(((unsigned)packed>>(8*i))&255U);
        CHECK(fd>=3 && fd<VIEW_CAPACITY && free_slot[fd]);
        free_slot[fd]=0;
        returned[i]=fd;
    }
    int rw=returned[0],a=returned[1],ro=returned[2],b=returned[3];
    CHECK(ram_view_fd(rw,O_RDWR,0) && ram_view_fd(a,O_RDWR,1) &&
          ram_view_fd(ro,O_RDONLY,0) && ram_view_fd(b,O_RDWR,1));
    CHECK(ram_view_map_denied(rw,1,PROT_READ,MAP_SHARED,0,EINVAL));
    CHECK(ram_view_map_denied(rw,VIEW_PAGE-1,PROT_READ,MAP_SHARED,0,EINVAL));
    CHECK(ram_view_map_denied(rw,2*VIEW_PAGE,PROT_READ,MAP_SHARED,0,EINVAL));
    CHECK(ram_view_map_denied(rw,VIEW_PAGE,PROT_READ,MAP_SHARED,VIEW_PAGE,EINVAL));
    CHECK(ram_view_map_denied(rw,VIEW_PAGE,PROT_READ,MAP_PRIVATE,0,EOPNOTSUPP));
    CHECK(ram_view_map_denied(rw,VIEW_PAGE,PROT_READ|PROT_EXEC,MAP_SHARED,0,EOPNOTSUPP));
    CHECK(ram_view_map_denied(ro,VIEW_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,0,EACCES));

    uint8_t *pa=mmap(NULL,VIEW_SOURCE,PROT_READ|PROT_WRITE,MAP_SHARED,a,0);
    uint8_t *pb=mmap(NULL,VIEW_SOURCE,PROT_READ|PROT_WRITE,MAP_SHARED,b,0);
    CHECK(pa!=MAP_FAILED && pb!=MAP_FAILED);
    for (size_t i=0;i<VIEW_SOURCE;++i) CHECK(pa[i]==0 && pb[i]==0);
    memset(pa,0x11,VIEW_PAGE);memset(pa+VIEW_PAGE,0x22,VIEW_PAGE);memset(pa+2*VIEW_PAGE,0x33,VIEW_PAGE);
    memset(pb,0x44,VIEW_PAGE);memset(pb+VIEW_PAGE,0x55,VIEW_PAGE);memset(pb+2*VIEW_PAGE,0x66,VIEW_PAGE);

    int alias=dup(rw);
    CHECK(alias>=0 && close(rw)==0);
    uint8_t *va=mmap(NULL,VIEW_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,alias,0);
    uint8_t *vb=mmap(NULL,VIEW_PAGE,PROT_READ,MAP_SHARED,ro,0);
    CHECK(va!=MAP_FAILED && vb!=MAP_FAILED);
    for (size_t i=0;i<VIEW_PAGE;++i) CHECK(va[i]==0x22 && vb[i]==0x55);
    va[0]=0x71;va[VIEW_PAGE-1]=0x72;
    CHECK(pa[VIEW_PAGE]==0x71 && pa[2*VIEW_PAGE-1]==0x72 &&
          pa[VIEW_PAGE-1]==0x11 && pa[2*VIEW_PAGE]==0x33 &&
          pb[VIEW_PAGE]==0x55 && pb[2*VIEW_PAGE-1]==0x55);
    // Observe genuine enforced RO permission without attempting a CPU
    // faulting store. An ordinary copyout must fail and leave it intact.
    CHECK(mprotect(vb,VIEW_PAGE,PROT_READ|PROT_WRITE)==-1 && errno==EFAULT);
    int zero=open("/dev/zero",O_RDONLY|O_CLOEXEC);
    CHECK(zero>=0 && read(zero,vb,1)==-1 && errno==EFAULT);
    CHECK(close(zero)==0 && vb[0]==0x55 && pb[VIEW_PAGE]==0x55);
    // RO view's last open descriptor closes while its mapping remains
    // readable and pins its independent ordinary backing.
    CHECK(close(ro)==0 && vb[VIEW_PAGE-1]==0x55);
    CHECK(munmap(pb,VIEW_SOURCE)==0);
    CHECK(ftruncate(b,VIEW_PAGE)==-1 && errno==EBUSY);
    CHECK(munmap(vb,VIEW_PAGE)==0 && ftruncate(b,VIEW_PAGE)==0);
    CHECK(munmap(pa,VIEW_SOURCE)==0);
    CHECK(ram_view_inherited_shrink(alias,a,b,va)==0);
    CHECK(close(alias)==0 && close(a)==0 && close(b)==0 &&
          own_fd_count(VIEW_CAPACITY)==before);
    puts("nvtest: actual bounded per-open ordinary RAM views, rights, independent backing and inherited retirement verified; no GPU mapping");
    return 0;
}

// Only the integration ISO with the stock QEMU machine promises no NVIDIA adapter.
// Manual invocations on real hardware still check the PCI query bounds.
int main(int argc, char **argv) {
    if (argc==5 && !strcmp(argv[1],"--fd-fixture-exec")) return fd_fixture_after_exec(argv);
    if (argc==5 && !strcmp(argv[1],"--principal-exec")) return principal_after_exec(argv);
    if (argc==5 && !strcmp(argv[1],"--fd-reservation-exec")) return reservation_after_exec(argv);
    if (argc==2 && !strcmp(argv[1],"--pin-retire-exec")) return pin_retire_exec();
#if NEKO_NV_FW_REJECTION == 0
    if (argc==2 && !strcmp(argv[1],"--hardware-report")) return hardware_report();
#endif
    int intel_dmar = argc == 2 && !strcmp(argv[1], "--intel-dmar");
    int headless = argc==2 && !strcmp(argv[1],"--headless-reservation");
    int mixed_ram = argc==2 && !strcmp(argv[1],"--mixed-ram");
    int pci_route = argc==2 && !strcmp(argv[1],"--pci-route");
    int no_gpu = pci_route || mixed_ram || headless || intel_dmar || (argc == 2 && !strcmp(argv[1], "--no-gpu"));
    int expected_fw = EXPECT_FW_MASK;
#if NEKO_NV_FW_REJECTION == 1 || NEKO_NV_FW_REJECTION == 2
    _Static_assert(EXPECT_FW_MASK==3, "rejection profile must contain both input firmware files");
    const char *label = NEKO_NV_FW_REJECTION==1 ? "gsp" : "ucodes";
    const char *marker = NEKO_NV_FW_REJECTION==1 ? "/etc/nvidia-fw-reject-gsp-test" : "/etc/nvidia-fw-reject-ucodes-test";
    CHECK(argc==2 && !strncmp(argv[1],"--reject-",9) && !strcmp(argv[1]+9,label));
    int fixture = open(marker,O_RDONLY);
    const char expected_marker[]="NVIDIA rejection fixture only\n";
    char marker_buf[sizeof(expected_marker)];
    CHECK(fixture>=0 && read(fixture,marker_buf,sizeof(marker_buf)) == (ssize_t)(sizeof(expected_marker)-1) &&
          !memcmp(marker_buf,expected_marker,sizeof(expected_marker)-1) && close(fixture)==0);
    expected_fw = NEKO_NV_FW_REJECTION==1 ? 2 : 1;
    no_gpu = 1;
#elif NEKO_NV_FW_REJECTION != 0
#error invalid firmware rejection profile
#else
    CHECK(argc == 1 || no_gpu);
#endif
    if (mixed_ram) {
        static const char expected_marker[]="Mixed native RAM fixture only\n";
        char marker_buf[sizeof(expected_marker)];
        int marker=open("/etc/nvidia-mixed-ram-test",O_RDONLY);
        CHECK(marker>=0 && read(marker,marker_buf,sizeof(marker_buf))==(ssize_t)(sizeof(expected_marker)-1) &&
              !memcmp(marker_buf,expected_marker,sizeof(expected_marker)-1) && close(marker)==0);
    }
    if (pci_route) {
        static const char expected_marker[]="Nested PCI route fixture only\n";
        char marker_buf[sizeof(expected_marker)];
        int marker=open("/etc/nvidia-pci-route-test",O_RDONLY);
        CHECK(marker>=0 && read(marker,marker_buf,sizeof(marker_buf))==(ssize_t)(sizeof(expected_marker)-1) &&
              !memcmp(marker_buf,expected_marker,sizeof(expected_marker)-1) && close(marker)==0);
    }
    int control = open("/dev/drivers/nvidia", O_RDONLY);
    CHECK(control >= 0);
    int fd = open("/dev/nvidiactl", O_RDWR);
    CHECK(fd >= 0);
    int independent = open("/dev/nvidiactl", O_RDONLY);
    CHECK(independent >= 0 && ioctl(control, 0xd02f, (unsigned long)fd) == 0 &&
          ioctl(control, 0xd02f, (unsigned long)independent) == 0);
    struct version v = {.cmd = '2'};
    CHECK(ioctl(fd, CHECK_VERSION, &v) == 0);
    CHECK(v.reply == 1 && !strcmp(v.string, "620.73.04"));
    v.cmd = 0;
    CHECK(ioctl(fd, CHECK_VERSION, &v) == 0);
    v.cmd = '1';
    strcpy(v.string, "620.0");
    CHECK(ioctl(fd, CHECK_VERSION, &v) == 0);
    v.cmd = 0;
    v.reply = 0;
    memset(v.string, 'x', sizeof(v.string));
    CHECK(ioctl(fd, CHECK_VERSION, &v) == -1 && errno == EINVAL);
    CHECK(v.reply == 1 && !strcmp(v.string, "620.73.04"));
    CHECK(ioctl(fd, CHECK_VERSION, NULL) == -1 && errno == EFAULT);
    CHECK(ioctl(fd, _IOWR('F', 210, int), &v) == -1 && errno == EOPNOTSUPP);
    CHECK(ioctl(fd, _IOWR('F', 200, struct version), &v) == -1 && errno == EOPNOTSUPP);
    if (no_gpu) CHECK(version_only_readiness(fd)==0);
    if (no_gpu) CHECK(named_control_fd_exhaustion(control,fd,independent)==0);
    // Three successful negotiations above. Bad/malformed/copy-failed requests don't increment.
    CHECK(ioctl(control, 0xd02f, (unsigned long)fd) == 3);
    CHECK(ioctl(control, 0xd02f, (unsigned long)independent) == 0);
    int alias = dup(fd);
    CHECK(alias >= 0 && ioctl(control, 0xd02f, (unsigned long)alias) == 3);
    CHECK(close(fd) == 0 &&
          ioctl(control, 0xd02f, (unsigned long)fd) == -1 && errno == EBADF);
    CHECK(mmap(NULL,4096,PROT_READ,MAP_SHARED,alias,0) == MAP_FAILED && errno == EOPNOTSUPP);
    // Real native PID tokens belong to the open file, not an integer fd slot.
    pid_t mine = getpid();
    CHECK(ioctl(control, 0xd031, PID_ARG(1,alias)) == -1 && errno == ENOENT);
    CHECK(ioctl(control, 0xd031, PID_ARG(0,alias)) == mine);
    CHECK(ioctl(control, 0xd031, PID_ARG(0,alias)) == -1 && errno == EBUSY);
    CHECK(ioctl(control, 0xd031, PID_ARG(1,independent)) == -1 && errno == ENOENT);
    struct process_info pi;
    memset(&pi, 0xff, sizeof(pi));
    CHECK(ioctl(control, 0xd032, &pi) == 1);
    CHECK(pi.pid == (uint32_t)mine && pi.flags == 0 && pi.flat_pid_namespace == 1 &&
          !pi.administrator && !pi.access_mask && pi.euid == UINT32_MAX &&
          !pi.euid_available && !pi.reserved && memchr(pi.name, 0, sizeof(pi.name)));
    const char *base = strrchr(pi.name,'/');
    CHECK(!strcmp(base ? base+1 : pi.name,"nvtest"));
    static const struct process_info readonly_pi;
    CHECK(ioctl(control, 0xd032, NULL) == -1 && errno == EFAULT);
    CHECK(ioctl(control, 0xd032, &readonly_pi) == -1 && errno == EFAULT);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct version query = {.cmd = '2'};
        _exit(ioctl(control, 0xd031, PID_ARG(1,alias)) == mine &&
              ioctl(control, 0xd031, PID_ARG(0,independent)) == getpid() &&
              ioctl(alias, CHECK_VERSION, &query) == 0 &&
              ioctl(control, 0xd02f, (unsigned long)alias) == 4 ? 0 : 1);
    }
    int child_status;
    CHECK(waitpid(child,&child_status,0) == child && WIFEXITED(child_status) && !WEXITSTATUS(child_status));
    // After wait/reap, lookup returns only the retained numeric identity.
    CHECK(ioctl(control, 0xd031, PID_ARG(1,independent)) == child);
    CHECK(ioctl(control, 0xd031, PID_ARG(1,alias)) == mine);
    CHECK(ioctl(control, 0xd031, PID_ARG(2,independent)) == 0);
    CHECK(ioctl(control, 0xd031, PID_ARG(2,independent)) == -1 && errno == ENOENT);
    CHECK(ioctl(control, 0xd031, PID_ARG(1,independent)) == -1 && errno == ENOENT);
    CHECK(ioctl(control, 0xd031, PID_ARG(3,alias)) == -1 && errno == EINVAL);
    CHECK(ioctl(control, 0xd031, PID_ARG(1,control)) == -1 && errno == EBADF);
    CHECK(ioctl(control, 0xd031, PID_ARG(1,-1)) == -1 && errno == EBADF);
    CHECK(ioctl(control, 0xd02f, (unsigned long)alias) == 4);
    CHECK(ioctl(control, 0xd02f, (unsigned long)independent) == 0);
    v.cmd = '2';
    CHECK(ioctl(independent, CHECK_VERSION, &v) == 0);
    CHECK(ioctl(control, 0xd02f, (unsigned long)independent) == 1);
    CHECK(close(alias) == 0 && close(independent) == 0);
    int fresh = open("/dev/nvidiactl", O_RDONLY);
    CHECK(fresh >= 0 && ioctl(control, 0xd02f, (unsigned long)fresh) == 0);
    CHECK(ioctl(control, 0xd031, PID_ARG(1,fresh)) == -1 && errno == ENOENT && close(fresh) == 0);
    CHECK(ioctl(control, 0xd02f, (unsigned long)control) == -1 && errno == EBADF);
    int write_only = open("/dev/nvidiactl", O_WRONLY);
    CHECK(write_only >= 0 && ioctl(control, 0xd02f, (unsigned long)write_only) == -1 &&
          errno == EBADF);
    CHECK(ioctl(control, 0xd031, PID_ARG(0,write_only)) == -1 && errno == EBADF && close(write_only) == 0);
    fd = control;
    int count = ioctl(fd, 0xd001, 0UL);
    CHECK(count >= 0);
    if (no_gpu) {
        CHECK(count == 0);
        CHECK(open("/dev/nvidia0", O_RDWR) == -1 && errno == ENOENT);
    }
    // The first index after the table must never return a made-up GPU or chip ID.
    CHECK(ioctl(fd, 0xd002, (unsigned long)count) == -1 && errno == EINVAL);
    CHECK(ioctl(fd, 0xd020, (unsigned long)count) == -1 && errno == EINVAL);
    CHECK(ioctl(fd, 0xd02d, (unsigned long)count) == -1 && errno == EINVAL);
    CHECK(ioctl(fd, 0xd02d, ~0UL) == 1); // pure conversion fixture: never a live adapter/owner
    // A private bounded DVSEC parser fixture, never evidence of a physical PDI.
    if (no_gpu) CHECK(ioctl(fd,0xd046,~0UL)==1);
    CHECK(ioctl(fd,0xd046,(unsigned long)count)==-1 && errno==EINVAL);
    // Reservation is software lifetime only. Never force a real GPU or a
    // fixture with active DMA, display or interrupt source into preattach.
    int boot = ioctl(fd, 0xd027, 0UL);
    printf("nvtest: firmware boot type %u\n", (unsigned)boot);
    if (no_gpu) CHECK(boot == 0 || boot == 2);  // host independently verifies provenance
    CHECK(ioctl(fd,0xd039,(unsigned long)count)==-1 && errno==EINVAL);
    if (no_gpu) {
        // On the measured fixture BIOS leaves BME clear; OVMF leaves BME set.
        // Neither case may modify the firmware's PCI Command value.
        unsigned long reservation = headless ? (boot==0 ? 1UL : 2UL) : 0UL;
        CHECK(ioctl(fd,0xd038,3UL)==-1 && errno==EINVAL);
        CHECK(ioctl(fd,0xd038,reservation)==1);
        printf("nvtest: verified PCI reservation profile %lu (no DMA or IRQ grant)\n",reservation);
    }
    unsigned long topology = intel_dmar ? 1UL : no_gpu ? 2UL : 0UL;
    CHECK(ioctl(fd, 0xd030, topology) == 1);
    CHECK(ioctl(fd, 0xd030, 3UL) == -1 && errno == EINVAL);
    printf("nvtest: verified DMA topology profile %lu (discovery only)\n", topology);
    CHECK(ioctl(fd, 0xd033, 0UL) == 1); // firmware screen origin only, never a fabricated GPU match
    CHECK(ioctl(fd, 0xd034, 0UL) == 1); // actual NVOC private probe catalog, not full RM/engine init
    CHECK(capability_metadata_checks(fd,no_gpu)==0);
    if (no_gpu) {
        CHECK(ioctl(fd,0xd04b,0UL)==1); // actual protected-root handoff and child re-registration; no grant
        CHECK(ioctl(fd,0xd04b,1UL)==-1 && errno==EINVAL);
        CHECK(ioctl(fd,0xd04d,0UL)==1); // actual independent startup owners drained/restarted; no full RM
        CHECK(ioctl(fd,0xd04d,1UL)==-1 && errno==EINVAL);
        CHECK(ioctl(fd,0xd04e,0UL)==1); // actual startup allocation-failure rollback/retry, no OBJSYS
        CHECK(ioctl(fd,0xd04e,1UL)==-1 && errno==EINVAL);
        CHECK(ioctl(fd,0xd053,0UL)==1); // actual pinned NvLog/DBG allocation-failure teardown/retry; no OBJSYS
        CHECK(ioctl(fd,0xd053,1UL)==-1 && errno==EINVAL);
        CHECK(ioctl(fd,0xd052,0UL)==1); // actual file-open lifecycle and protected current node identity
        CHECK(ioctl(fd,0xd052,1UL)==-1 && errno==EINVAL);
        // The qualified stock/DMAR Q35 guests require the verified
        // compatible single MCFG window. An unqualified headless
        // inventory may explicitly be unavailable, never faked positive.
        int mcfg=ioctl(fd,0xd054,0UL);
        CHECK(mcfg==0 || mcfg==1);
        if (!headless) CHECK(mcfg==1);
        CHECK(ioctl(fd,0xd054,1UL)==-1 && errno==EINVAL);
        // Native AML/I2C registration, runtime PM and suspend notifier are
        // unavailable. Test exact no-service status, not hardware power state.
        CHECK(ioctl(fd,0xd056,0UL)==1);
        CHECK(ioctl(fd,0xd056,1UL)==-1 && errno==EINVAL);
        // These are actual below-4GiB CPU allocation checks and measured
        // usable high RAM inventory, not a device address or DMA mapping.
        int low_ram=ioctl(fd,0xd055,0UL);
        CHECK(low_ram==1 || low_ram==2);
        if (mixed_ram) CHECK(low_ram==2); // actual usable high RAM is mandatory, never synthesize a result
        CHECK(ioctl(fd,0xd055,1UL)==-1 && errno==EINVAL);
        // Actual native ancestor provenance only. An unavailable route
        // is reported explicitly, never as a successful mediated path.
        int route=ioctl(fd,0xd057,0UL);
        CHECK(route>=0 && route<=2);
        if (pci_route) {
            CHECK(route==2 && ioctl(fd,0xd057,1UL)==2);
            puts("nvtest: strict actual nested PCIe route and unrelated sibling denial verified");
        }
        CHECK(ioctl(fd,0xd057,2UL)==-1 && errno==EINVAL);
        // Completed native anonymous file-private constructor and actual
        // prepublication failure/restart checks only, no user RM client.
        CHECK(ioctl(fd,0xd058,0UL)==1);
        CHECK(ioctl(fd,0xd058,1UL)==-1 && errno==EINVAL);
        // Completed prepublication coarse passive worker fixture. No actual
        // vendor RM timer, IRQ source, device or ongoing service is exposed.
        CHECK(ioctl(fd,0xd059,0UL)==1);
        CHECK(ioctl(fd,0xd059,1UL)==-1 && errno==EINVAL);
        // All current controlled Q35 profiles are measured ordinary x86.
        // A blocked/unknown/active CC report is distinct, not a pass for
        // this profile. The no-service result grants no device or mapping.
        int tdisp=ioctl(fd,0xd05a,0UL);
        printf("nvtest: native TDISP profile %d (%s; no device grant)\n",
               tdisp,tdisp==1?"ordinary x86, service absent":tdisp==2?"blocked CC platform":"unavailable diagnostic");
        CHECK(tdisp==1);
        CHECK(ioctl(fd,0xd05a,1UL)==-1 && errno==EINVAL);
        printf("nvtest: native PCI upstream route status %d (%s; read-only, no DMA grant)\n",
               route,route==2?"actual PCIe ancestor route":route==1?"actual flat host route":"unavailable");
        printf("nvtest: native below-4GiB CPU RAM status %d (usable high RAM %s; no DMA grant)\n",
               low_ram,low_ram==2?"present":"absent");
        printf("nvtest: immutable native MCFG contract %s (discovery only, no DMA grant)\n",
               mcfg==1?"verified":"unavailable");
    }
    CHECK(ioctl(fd,0xd03f,0UL)==1); // honest optional-service absence: no enterprise/FD/peer grants
    CHECK(ioctl(fd,0xd03f,1UL)==-1 && errno==EINVAL);
    if (no_gpu) {
        CHECK(ioctl(fd,0xd049,0UL)==1); // real private RAM-file/TASK_SIZE lifecycle fixture, not a GPU suspend
        CHECK(ioctl(fd,0xd049,1UL)==-1 && errno==EINVAL);
    }
    CHECK(ioctl(fd,0xd045,0UL)==1); // exact x86 whole-cache unavailable status, no fabricated coherency or cache operation
    CHECK(ioctl(fd,0xd045,1UL)==-1 && errno==EINVAL);
    CHECK(ioctl(fd,0xd041,0UL)==1); // private trace fixture + real aggregate, no fabricated GPU events
    CHECK(ioctl(fd,0xd041,1UL)==-1 && errno==EINVAL);
    if (no_gpu) CHECK(pin_lifecycle_checks(fd)==0);
    if (no_gpu) CHECK(vendor_pin_abi_checks(fd)==0);
    if (no_gpu) CHECK(fd_lifecycle_checks(fd)==0);
    if (no_gpu) CHECK(principal_checks(fd)==0);
    if (no_gpu) CHECK(per_open_ram_checks(fd)==0);
    if (no_gpu) CHECK(reservation_checks(fd)==0);
    CHECK(ioctl(fd,0xd040,0UL)==1); // real completed probe/control lifecycle only; no full RM state
    CHECK(ioctl(fd,0xd040,1UL)==-1 && errno==EINVAL);
    CHECK(ioctl(fd,0xd03d,0UL)==1); // idle private page pool vs live/pinned allocations; no peer DMA/coherent GPU claim
    CHECK(ioctl(fd,0xd03d,1UL)==-1 && errno==EINVAL);
    int rng_state=ioctl(fd,0xd03c,0UL);
    CHECK(rng_state==0 || rng_state==1);
    if (no_gpu) CHECK(rng_state==0); // no VM timing/PRNG fallback accepted as native entropy
    if (no_gpu) {
        // Actual official P384 operation must deny unavailable native entropy
        // in this guest. Hosted positive math is not native key readiness.
        CHECK(ioctl(fd,0xd04f,0UL)==1);
        CHECK(ioctl(fd,0xd04f,1UL)==-1 && errno==EINVAL);
    }
    CHECK(ioctl(fd,0xd03c,1UL)==-1 && errno==EINVAL);
    printf("nvtest: native entropy source %s (availability only)\n",rng_state ? "available" : "unavailable");
    CHECK(ioctl(fd,0xd03b,0UL)==1); // actual host frame pins/compound/scatter lifetime, not VRAM or general PMA
    CHECK(ioctl(fd,0xd03b,1UL)==-1 && errno==EINVAL);
    CHECK(ioctl(fd,0xd03a,0UL)==1);
    int system_facts = ioctl(fd,0xd03a,1UL);
    CHECK(system_facts>=0 && !(system_facts>>6));
    unsigned switch_fact=system_facts&3u, s0ix_fact=(system_facts>>2)&3u, notebook_fact=(system_facts>>4)&3u;
    CHECK(switch_fact<=2 && s0ix_fact<=2 && notebook_fact<=2);
    if (no_gpu) CHECK(switch_fact!=2); // no fabricated NVIDIA bridge; unknown is legitimate
    CHECK(ioctl(fd,0xd03a,2UL)==-1 && errno==EINVAL);
    static const char *fact_names[]={"unknown","no","yes"};
    printf("nvtest: real platform facts NVSwitch=%s S0ix=%s notebook=%s\n",
           fact_names[switch_fact],fact_names[s0ix_fact],fact_names[notebook_fact]);
    CHECK(ioctl(fd,0xd03e,0UL)==1);
    CHECK(ioctl(fd,0xd03e,1UL)==1); // native AML namespace unavailable; physical battery unknown (not "no")
    int static_config=ioctl(fd,0xd03e,2UL);
    CHECK(static_config==0 || static_config==1);
    if (!switch_fact || !s0ix_fact || !notebook_fact) CHECK(static_config==0);
    CHECK(ioctl(fd,0xd03e,3UL)==-1 && errno==EINVAL);
    printf("nvtest: ACPI namespace service unavailable, battery unknown; private upstream static config %s\n",
           static_config ? "checked" : "blocked by platform readiness");
    CHECK(ioctl(fd, 0xd036, 0UL) == 1); // truthful measured CC facts, not an attestation or confidential GPU grant
    CHECK(ioctl(fd, 0xd035, 0UL) == 1); // real native RM platform/time/barrier and checked debug registry callbacks
    CHECK(ioctl(fd, 0xd02e, 0UL) == 1);  // public fixed-vector interoperability only
    CHECK(ioctl(fd, 0xd04a, 0UL) == 1);  // fixed public DER metadata/segmentation, never certificate trust
    CHECK(ioctl(fd, 0xd04a, 1UL) == -1 && errno == EINVAL);
    CHECK(ioctl(fd, 0xd04c, 0UL) == 1); // fixed public P384/RSA vectors: signature math only, not certificate trust
    CHECK(ioctl(fd, 0xd04c, 1UL) == -1 && errno == EINVAL);
    int fw_mask = ioctl(fd, 0xd021, 0UL);
    CHECK(fw_mask == expected_fw);
    CHECK(ioctl(fd, 0xd024, 0UL) == 1);
    int gsp_stage = ioctl(fd, 0xd026, 0UL);
    CHECK(gsp_stage == !!(expected_fw & 1));
    uint32_t input = 0x6e76636f, wrong = 0x12345678;
    static const uint32_t readonly = 0x6e76636f;
    CHECK(ioctl(fd, 0xd028, &input) == 1 && input == 0x6e76706f);
    CHECK(ioctl(fd, 0xd028, &wrong) == -1 && errno == EFAULT && wrong == 0x12345678);
    CHECK(ioctl(fd, 0xd028, NULL) == -1 && errno == EFAULT);
    CHECK(ioctl(fd, 0xd028, &readonly) == -1 && errno == EFAULT);
    CHECK(ioctl(fd, 0xd029, no_gpu ? 1UL : 0UL) == 1);
    if (no_gpu) puts("nvtest: QEMU pci-testdev BAR mapping and teardown passed");
    int ucodes_stage = ioctl(fd, 0xd02a, 0UL);
    CHECK(ucodes_stage == !!(expected_fw & 2));
#if NEKO_NV_FW_REJECTION != 0
    printf("nvtest: verified firmware rejection %s mask=%d gsp=%d ucodes=%d\n",
           label,fw_mask,gsp_stage,ucodes_stage);
#endif
    CHECK(ioctl(fd, 0xd02b, 0UL) == 1);
    CHECK(ioctl(fd, 0xd02c, 0UL) == 1);
    for (int i = 0; i < 16; ++i) {
        CHECK(ioctl(fd, 0xd022, 0) == 1);
        CHECK(ioctl(fd, 0xd023, 0) == 1);
        CHECK(ioctl(fd, 0xd025, 0UL) == 1);
    }
    CHECK(close(fd) == 0);
#if NEKO_NV_FW_REJECTION == 0
    if (no_gpu) CHECK(hardware_report_guest_check()==0);
#endif
    puts("nvtest: version negotiation, PCI, firmware staging, NVPort, host-page mappings and RM TLS passed");
    return 0;
}
