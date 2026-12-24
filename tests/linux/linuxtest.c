// linuxtest — a static Linux (musl) program that exercises Nekotia's Linux compatibility layer
// (runtime/src/core/linux.cpp). Built by the Makefile with build/sysroot/bin/neko-cc; the kernel self test
// runs it and expects exit code 0. Usage: linuxtest [net]   (net: also DNS + HTTP to example.com)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <arpa/inet.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

static int passed, failed, quiet;

static void check(int ok, const char* what) {
    if (ok) {
        passed++;
        if (!quiet) printf("  ok    %s\n", what);
    } else {
        failed++;
        printf("  FAIL  %s (errno %d: %s)\n", what, errno, strerror(errno));
    }
}

static int counter;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void* worker(void* arg) {
    for (int i = 0; i < 10000; i++) {
        pthread_mutex_lock(&lock);
        counter++;
        pthread_mutex_unlock(&lock);
    }
    return (void*)((long)arg * 2);
}

static __thread int tls_value = 7;

static void* tls_worker(void* arg) {
    (void)arg;
    tls_value = 99;  // its own copy
    return (void*)(long)tls_value;
}

static void files(void) {
    mkdir("/tmp/lx", 0755);
    int fd = open("/tmp/lx/a.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    check(fd >= 0, "open(O_CREAT)");
    check(write(fd, "hello linux\n", 12) == 12, "write");
    close(fd);
    FILE* f = fopen("/tmp/lx/a.txt", "r");
    char line[64] = {0};
    check(f && fgets(line, sizeof line, f) && strcmp(line, "hello linux\n") == 0, "fopen + fgets read it back");
    if (f) fclose(f);
    struct stat st;
    check(stat("/tmp/lx/a.txt", &st) == 0 && st.st_size == 12 && S_ISREG(st.st_mode), "stat: size and S_ISREG");
    check(stat("/tmp/lx", &st) == 0 && S_ISDIR(st.st_mode), "stat: a directory");
    check(stat("/nope", &st) == -1 && errno == ENOENT, "stat of a missing file: ENOENT");
    DIR* d = opendir("/tmp/lx");
    int found = 0;
    struct dirent* e;
    while (d && (e = readdir(d)))
        if (strcmp(e->d_name, "a.txt") == 0 && e->d_type == DT_REG) found = 1;
    if (d) closedir(d);
    check(found, "opendir/readdir finds the file");
    check(rename("/tmp/lx/a.txt", "/tmp/lx/b.txt") == 0 && access("/tmp/lx/b.txt", F_OK) == 0, "rename + access");
    fd = open("/tmp/lx/b.txt", O_RDONLY);
    char buf[5] = {0};
    check(pread(fd, buf, 4, 6) == 4 && memcmp(buf, "linu", 4) == 0 && lseek(fd, 0, SEEK_CUR) == 0, "pread keeps the offset");
    void* m = mmap(NULL, 12, PROT_READ, MAP_PRIVATE, fd, 0);
    check(m != MAP_FAILED && memcmp(m, "hello", 5) == 0, "mmap of a file");
    close(fd);
    check(unlink("/tmp/lx/b.txt") == 0 && rmdir("/tmp/lx") == 0, "unlink + rmdir");
    char cwd[128];
    check(chdir("/etc") == 0 && getcwd(cwd, sizeof cwd) && strcmp(cwd, "/etc") == 0, "chdir + getcwd");
    chdir("/");
}

// Regression: the kernel's file read cap must never truncate mmap silently.
static void large_readonly_mapping(void) {
    const size_t chunk = 1u << 20, prefix = 4096, length = chunk + 4096 + 19;
    const char *name = "/tmp/neko-linuxtest-mmap-large";
    int fd = open(name,O_RDWR|O_CREAT|O_TRUNC,0600);
    int made = fd >= 0 && ftruncate(fd,(off_t)(prefix+length)) == 0 &&
        pwrite(fd,"ABCD",4,(off_t)(prefix+chunk-2)) == 4 &&
        pwrite(fd,"END",3,(off_t)(prefix+length-3)) == 3;
    if (fd >= 0) close(fd);
    check(made,"large file mmap fixture: markers straddle short-read boundary and EOF");
    if (!made) { unlink(name); return; }
    fd = open(name,O_RDONLY);
    if (fd < 0) { check(0,"large read-only file reopened"); unlink(name); return; }
    check(lseek(fd,37,SEEK_SET) == 37,"select nonzero original offset before mapping");
    size_t rounded = (length+4095) & ~(size_t)4095;
    unsigned char *m = mmap(NULL,rounded,PROT_READ,MAP_PRIVATE,fd,(off_t)prefix);
    int filled = m != MAP_FAILED && !memcmp(m+chunk-2,"ABCD",4) &&
        !memcmp(m+length-3,"END",3) && !m[length] && !m[rounded-1];
    check(filled,"read-only file mapping: nonzero offset, bytes after 1 MiB, zero-filled final page");
    if (m != MAP_FAILED) {
        check(pread(fd,m+chunk,1,0) == -1 && errno == EFAULT && lseek(fd,0,SEEK_CUR) == 37,
              "large file mapping retains read-only permissions and does not move the shared file offset");
        munmap(m,rounded);
    }
    close(fd); unlink(name);
}

static void memory(void) {
    char* big = malloc(8 << 20);
    check(big != NULL, "malloc 8 MiB");
    if (big) {
        memset(big, 0x5A, 8 << 20);
        check(big[(8 << 20) - 1] == 0x5A, "touch all of it");
        free(big);
    }
    void* small[1000];
    for (int i = 0; i < 1000; i++) small[i] = malloc(16 + i);
    for (int i = 0; i < 1000; i++) free(small[i]);
    check(1, "1000 small allocations (brk heap)");
    char* p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED && p[12345] == 0, "anonymous mmap is zeroed");
    if (p != MAP_FAILED) check(munmap(p, 1 << 20) == 0, "munmap");
}

static void threads(void) {
    pthread_t t[4];
    for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, (void*)i);
    long sum = 0;
    for (int i = 0; i < 4; i++) {
        void* r;
        pthread_join(t[i], &r);
        sum += (long)r;
    }
    check(counter == 40000 && sum == 12, "4 threads, a mutex, join with results");
    pthread_t u;
    void* r;
    pthread_create(&u, NULL, tls_worker, NULL);
    pthread_join(u, &r);
    check((long)r == 99 && tls_value == 7, "thread-local storage per thread");
}

static void pipes_and_time(void) {
    int p[2];
    check(pipe(p) == 0, "pipe");
    struct pollfd pf = {p[0], POLLIN, 0};
    check(poll(&pf, 1, 0) == 0, "poll: an empty pipe is not readable");
    write(p[1], "x", 1);
    check(poll(&pf, 1, 100) == 1 && (pf.revents & POLLIN), "poll: readable after a write");
    fcntl(p[0], F_SETFL, O_NONBLOCK);
    char c;
    read(p[0], &c, 1);
    check(read(p[0], &c, 1) == -1 && errno == EAGAIN, "non-blocking read: EAGAIN");
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(p[0], &rs);
    struct timeval tv = {0, 20000};
    check(select(p[0] + 1, &rs, NULL, NULL, &tv) == 0, "select times out");
    close(p[0]);
    close(p[1]);

    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    usleep(50000);
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    check(ms >= 45 && ms < 500, "usleep(50 ms) and CLOCK_MONOTONIC");
    time_t now = time(NULL);
    check(now > 1700000000, "time(): the RTC date");
    struct utsname u;
    check(uname(&u) == 0 && strcmp(u.machine, "x86_64") == 0, "uname");
    unsigned char rnd[32] = {0};
    int fd = open("/dev/urandom", O_RDONLY);
    check(fd >= 0 && read(fd, rnd, 32) == 32 && (rnd[0] | rnd[1] | rnd[2] | rnd[3]), "/dev/urandom");
    close(fd);
    check(isatty(1) == 1 || isatty(1) == 0, "isatty answers");
}

static volatile sig_atomic_t got_signal;
static volatile double handler_math;

static void on_usr1(int sig) {
    got_signal = sig;
    handler_math = 1.0;
    for (int i = 0; i < 100; i++) handler_math = handler_math * 1.5 + 0.25;  // clobbers the FPU registers
}

struct interrupter {
    int fd;
    int write_after;
};

static void* interrupt_later(void* arg) {
    struct interrupter* it = arg;
    sigset_t s;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &s, NULL);  // the main thread must be the one that takes it
    usleep(50000);
    kill(getpid(), SIGUSR1);
    if (it->write_after) {
        usleep(50000);
        write(it->fd, "z", 1);
    }
    return NULL;
}

static void signals(void) {
    struct sigaction sa = {0};
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    double before = 3.25;
    got_signal = 0;
    raise(SIGUSR1);
    double after = before * 2;
    check(got_signal == SIGUSR1 && handler_math > 1e10 && after == 6.5, "a signal handler runs; the FPU state survives it");

    sigset_t s, old;
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    got_signal = 0;
    sigprocmask(SIG_BLOCK, &s, &old);
    raise(SIGUSR1);
    int blocked_ok = got_signal == 0;
    sigprocmask(SIG_SETMASK, &old, NULL);
    check(blocked_ok && got_signal == SIGUSR1, "sigprocmask holds a signal back until it is unblocked");

    int p[2];
    pipe(p);
    struct interrupter it = {p[1], 0};
    pthread_t t;
    pthread_create(&t, NULL, interrupt_later, &it);
    char c;
    errno = 0;
    ssize_t n = read(p[0], &c, 1);
    pthread_join(t, NULL);
    check(n == -1 && errno == EINTR, "a blocking read cut short by a signal: EINTR");

    sa.sa_flags = SA_RESTART;
    sigaction(SIGUSR1, &sa, NULL);
    it.write_after = 1;
    got_signal = 0;
    pthread_create(&t, NULL, interrupt_later, &it);
    n = read(p[0], &c, 1);
    pthread_join(t, NULL);
    check(n == 1 && c == 'z' && got_signal == SIGUSR1, "SA_RESTART: the read goes on after the handler");
    close(p[0]);
    close(p[1]);

    sa.sa_flags = SA_RESETHAND;
    sigaction(SIGUSR1, &sa, NULL);
    raise(SIGUSR1);
    struct sigaction now;
    sigaction(SIGUSR1, NULL, &now);
    check(now.sa_handler == SIG_DFL, "SA_RESETHAND: back to the default after one signal");

    pid_t pid = fork();
    if (pid == 0) {
        signal(SIGTERM, SIG_IGN);
        raise(SIGTERM);
        _exit(9);
    }
    int status;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 9, "SIG_IGN: an ignored signal does nothing");
    pid = fork();
    if (pid == 0) {
        raise(SIGTERM);
        _exit(9);
    }
    waitpid(pid, &status, 0);
    check(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM, "the default action of SIGTERM ends the child (WTERMSIG)");
}

static int send_fd(int sock, int fd, const char* text) {
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec io = {(void*)text, strlen(text)};
    struct msghdr m = {0};
    m.msg_iov = &io;
    m.msg_iovlen = 1;
    m.msg_control = control;
    m.msg_controllen = sizeof control;
    struct cmsghdr* c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(int));
    return (int)sendmsg(sock, &m, 0);
}

static int receive_fd(int sock, char* text, size_t size) {
    char control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec io = {text, size};
    struct msghdr m = {0};
    m.msg_iov = &io;
    m.msg_iovlen = 1;
    m.msg_control = control;
    m.msg_controllen = sizeof control;
    ssize_t n = recvmsg(sock, &m, 0);
    if (n <= 0) return -1;
    text[n] = 0;
    struct cmsghdr* c = CMSG_FIRSTHDR(&m);
    if (!c || c->cmsg_type != SCM_RIGHTS) return -2;
    int fd;
    memcpy(&fd, CMSG_DATA(c), sizeof fd);
    return fd;
}

static void unix_sockets(void) {
    int sv[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair(AF_UNIX, SOCK_STREAM)");
    char buf[64] = {0};
    check(write(sv[0], "ping", 4) == 4 && read(sv[1], buf, sizeof buf) == 4 && memcmp(buf, "ping", 4) == 0,
          "AF_UNIX stream: bytes go across");
    fcntl(sv[1], F_SETFL, O_NONBLOCK);
    check(read(sv[1], buf, sizeof buf) == -1 && errno == EAGAIN, "non-blocking AF_UNIX read: EAGAIN");
    struct pollfd pf = {sv[1], POLLIN, 0};
    write(sv[0], "x", 1);
    check(poll(&pf, 1, 100) == 1 && (pf.revents & POLLIN), "poll on an AF_UNIX socket");
    read(sv[1], buf, 1);
    close(sv[0]);
    check(read(sv[1], buf, sizeof buf) == 0, "the peer closed: end of stream");
    close(sv[1]);

    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    write(sv[0], "one", 3);
    write(sv[0], "two!", 4);
    int a = (int)read(sv[1], buf, sizeof buf), b = (int)read(sv[1], buf, sizeof buf);
    check(a == 3 && b == 4 && memcmp(buf, "two!", 4) == 0, "SOCK_SEQPACKET keeps message boundaries");
    close(sv[0]);
    close(sv[1]);

    // A file descriptor through a socket to another process: the child writes into our pipe.
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    int p[2];
    pipe(p);
    pid_t pid = fork();
    if (pid == 0) {
        char t[32];
        int fd = receive_fd(sv[1], t, sizeof t - 1);
        if (fd < 0 || strcmp(t, "here") != 0) _exit(1);
        write(fd, "via-fd", 6);
        _exit(0);
    }
    send_fd(sv[0], p[1], "here");
    close(p[1]);
    memset(buf, 0, sizeof buf);
    ssize_t n = read(p[0], buf, sizeof buf);
    int status;
    waitpid(pid, &status, 0);
    check(n == 6 && strcmp(buf, "via-fd") == 0 && WEXITSTATUS(status) == 0, "SCM_RIGHTS: a pipe passed to a child");
    close(p[0]);
    close(sv[0]);
    close(sv[1]);

    // A named server and a client in another process: a path, then the abstract namespace.
    for (int abstract = 0; abstract < 2; abstract++) {
        struct sockaddr_un addr = {0};
        addr.sun_family = AF_UNIX;
        socklen_t len;
        if (abstract) {
            memcpy(addr.sun_path, "\0nekotest", 9);
            len = offsetof(struct sockaddr_un, sun_path) + 9;
        } else {
            strcpy(addr.sun_path, "/tmp/test.sock");
            len = sizeof addr;
        }
        int server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        int ok = bind(server, (struct sockaddr*)&addr, len) == 0 && listen(server, 4) == 0;
        pid = fork();
        if (pid == 0) {
            int c = socket(AF_UNIX, SOCK_STREAM, 0);
            if (connect(c, (struct sockaddr*)&addr, len) != 0) _exit(2);
            write(c, "hello server", 12);
            char r[8] = {0};
            read(c, r, 2);
            _exit(strcmp(r, "ok") == 0 ? 0 : 3);
        }
        int conn = accept(server, NULL, NULL);
        memset(buf, 0, sizeof buf);
        ssize_t got = read(conn, buf, 12);
        struct ucred cred;
        socklen_t cl = sizeof cred;
        int cred_ok = getsockopt(conn, SOL_SOCKET, SO_PEERCRED, &cred, &cl) == 0 && cred.pid == pid;
        write(conn, "ok", 2);
        waitpid(pid, &status, 0);
        check(ok && got == 12 && strcmp(buf, "hello server") == 0 && WEXITSTATUS(status) == 0 && cred_ok,
              abstract ? "AF_UNIX abstract name: listen/accept/connect, SO_PEERCRED" : "AF_UNIX path: listen/accept/connect, SO_PEERCRED");
        close(conn);
        close(server);
    }
}

static void event_objects(void) {
    int efd = eventfd(0, EFD_NONBLOCK);
    uint64_t v = 3;
    check(write(efd, &v, 8) == 8 && write(efd, &v, 8) == 8 && read(efd, &v, 8) == 8 && v == 6, "eventfd: writes add up, a read takes all");
    check(read(efd, &v, 8) == -1 && errno == EAGAIN, "eventfd: empty and non-blocking: EAGAIN");

    int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec its = {{0, 0}, {0, 30 * 1000000}};
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    timerfd_settime(tfd, 0, &its, NULL);
    check(read(tfd, &v, 8) == 8 && v == 1, "timerfd: one expiration");
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    check(ms >= 25 && ms < 300, "timerfd: after about 30 ms");

    int ep = epoll_create1(EPOLL_CLOEXEC);
    int p[2];
    pipe(p);
    struct epoll_event ev = {EPOLLIN, {.u64 = 77}}, out[4];
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    ev.data.u64 = 88;
    epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
    check(epoll_wait(ep, out, 4, 0) == 0, "epoll_wait: nothing ready yet");
    write(p[1], "e", 1);
    int n = epoll_wait(ep, out, 4, 100);
    check(n == 1 && out[0].data.u64 == 77 && (out[0].events & EPOLLIN), "epoll_wait: the pipe, with its data");
    char c;
    read(p[0], &c, 1);
    its.it_value.tv_nsec = 20 * 1000000;
    timerfd_settime(tfd, 0, &its, NULL);
    n = epoll_wait(ep, out, 4, 1000);
    check(n == 1 && out[0].data.u64 == 88, "epoll_wait wakes for a timerfd");
    close(ep);
    close(tfd);
    close(efd);
    close(p[0]);
    close(p[1]);

    int m = memfd_create("buffer", MFD_CLOEXEC);
    check(m >= 0 && ftruncate(m, 3 * 4096) == 0, "memfd_create + ftruncate");
    char* map = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
    strcpy(map + 5000, "shared!");
    pid_t pid = fork();
    if (pid == 0) {
        char* again = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, m, 0);
        _exit(strcmp(again + 5000, "shared!") == 0 && (strcpy(again + 9000, "back"), 1) ? 0 : 1);
    }
    int status;
    waitpid(pid, &status, 0);
    struct stat st;
    char text[8] = {0};
    pread(m, text, 4, 9000);
    check(WEXITSTATUS(status) == 0 && strcmp(map + 9000, "back") == 0 && strcmp(text, "back") == 0 && fstat(m, &st) == 0 &&
              st.st_size == 3 * 4096,
          "memfd: MAP_SHARED between processes, read() sees the same bytes");
    close(m);
}

extern char** environ;

// Bounded concurrent protection/unmap regression. Threads use disjoint
// freshly allocated private regions in the same address space, never write
// a read-only page, and never address the other worker's mappings. Yielding
// creates scheduling opportunities but does not assert a CPU migration.
enum { VM_ROUNDS=12, VM_PAGE=4096, VM_WORKERS=2 };
struct vm_start { atomic_uint ready, go; };
struct vm_worker {
    struct vm_start *start;
    unsigned id, round;
    int error;
    const char *failed_at;
};

#define VM_EXPECT(expression, stage) do { \
    if (!(expression)) { w->failed_at=(stage); w->error=EIO; goto done; } \
} while (0)
#define VM_SYSCALL(expression, stage) do { \
    if (!(expression)) { w->failed_at=(stage); w->error=errno; goto done; } \
} while (0)
static void *private_vm_worker(void *arg) {
    struct vm_worker *w=arg;
    volatile uint8_t *p=MAP_FAILED;
    size_t bytes=0;
    atomic_fetch_add_explicit(&w->start->ready,1,memory_order_release);
    while (!atomic_load_explicit(&w->start->go,memory_order_acquire))
        sched_yield();
    for (w->round=0;w->round<VM_ROUNDS;++w->round) {
        uint8_t tag=(uint8_t)(0x21+64*w->id+w->round);
        uint8_t tag2=(uint8_t)(tag^0xffu);
        bytes=2*VM_PAGE;
        p=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        VM_SYSCALL(p!=MAP_FAILED,"mmap two private pages");
        VM_EXPECT(!p[0] && !p[VM_PAGE-1] && !p[VM_PAGE] && !p[bytes-1],"initial zero fill");
        p[0]=p[VM_PAGE-1]=tag;
        p[VM_PAGE]=p[bytes-1]=tag2;
        VM_SYSCALL(mprotect((void*)p,VM_PAGE,PROT_READ)==0,"first page read-only");
        VM_SYSCALL(sched_yield()==0,"yield after first protection");
        VM_EXPECT(p[0]==tag && p[VM_PAGE-1]==tag && p[VM_PAGE]==tag2 && p[bytes-1]==tag2,"contents after first protection");
        VM_SYSCALL(mprotect((void*)p,VM_PAGE,PROT_READ|PROT_WRITE)==0,"first page restore read/write");
        p[VM_PAGE-1]=(uint8_t)(tag^0x0fu);
        VM_SYSCALL(mprotect((void*)(p+VM_PAGE),VM_PAGE,PROT_READ)==0,"second page read-only");
        VM_SYSCALL(sched_yield()==0,"yield after second protection");
        VM_EXPECT(p[VM_PAGE-1]==(uint8_t)(tag^0x0fu) && p[VM_PAGE]==tag2 && p[bytes-1]==tag2,"contents after second protection");
        VM_SYSCALL(mprotect((void*)(p+VM_PAGE),VM_PAGE,PROT_READ|PROT_WRITE)==0,"second page restore read/write");
        p[VM_PAGE]=(uint8_t)(tag2^0x0fu);
        VM_EXPECT(p[0]==tag && p[VM_PAGE]==(uint8_t)(tag2^0x0fu),"write after restore");
        VM_SYSCALL(munmap((void*)p,bytes)==0,"unmap two private pages");
        p=MAP_FAILED;
        // Fresh placement, not MAP_FIXED: never race another thread for an
        // unmapped address. Check that reallocation exposes no old contents.
        bytes=VM_PAGE;
        p=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        VM_SYSCALL(p!=MAP_FAILED,"fresh private remap");
        VM_EXPECT(!p[0] && !p[bytes/2] && !p[bytes-1],"fresh remap zero fill");
        p[0]=tag2;p[bytes-1]=tag;
        VM_SYSCALL(sched_yield()==0,"yield after fresh remap");
        VM_EXPECT(p[0]==tag2 && p[bytes-1]==tag,"fresh remap contents");
        VM_SYSCALL(munmap((void*)p,bytes)==0,"unmap fresh page");
        p=MAP_FAILED;
    }
done:
    if (p!=MAP_FAILED && munmap((void*)p,bytes)<0 && !w->failed_at) {
        w->failed_at="cleanup munmap";w->error=errno;
    }
    return NULL;
}
#undef VM_EXPECT
#undef VM_SYSCALL

static void concurrent_private_memory(void) {
    struct vm_start start={0};
    struct vm_worker w[VM_WORKERS]={0};
    pthread_t thread[VM_WORKERS];
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME,&deadline)!=0) {
        check(0,"SMP private VM: read join deadline");
        return;
    }
    deadline.tv_sec+=10;
    unsigned started=0;
    int create_error=0;
    for (unsigned i=0;i<VM_WORKERS;++i) {
        w[i].start=&start;w[i].id=i;
        create_error=pthread_create(&thread[i],NULL,private_vm_worker,&w[i]);
        if (create_error) break;
        ++started;
    }
    // Both threads must reach their start gates. A deadline prevents an
    // unavailable worker from leaving its peer waiting forever.
    struct timespec now;
    int ready_error=0;
    while (atomic_load_explicit(&start.ready,memory_order_acquire)<started) {
        if (clock_gettime(CLOCK_REALTIME,&now)!=0 ||
            now.tv_sec>deadline.tv_sec ||
            (now.tv_sec==deadline.tv_sec && now.tv_nsec>=deadline.tv_nsec)) {
            ready_error=ETIMEDOUT;break;
        }
        sched_yield();
    }
    atomic_store_explicit(&start.go,1,memory_order_release);
    int ok=started==VM_WORKERS && !ready_error;
    if (create_error) printf("  SMP private VM: pthread_create error %d (%s)\n",create_error,strerror(create_error));
    if (ready_error) puts("  SMP private VM: worker start deadline expired");
    for (unsigned i=0;i<started;++i) {
        int e=pthread_timedjoin_np(thread[i],NULL,&deadline);
        if (e) {
            printf("  FAIL  SMP private VM: worker %u join error %d (%s)\n",i,e,strerror(e));
            fflush(stdout);
            _Exit(1); // do not return while a worker could still use the stack fixture
        }
        if (w[i].failed_at) {
            printf("  SMP private VM: worker %u round %u: %s, errno %d (%s)\n",
                   i,w[i].round,w[i].failed_at,w[i].error,strerror(w[i].error));
            ok=0;
        }
    }
    check(ok,"SMP private VM: two threads, distinct private mappings and protection/remap integrity");
}

// Device shared mappings implement a deliberately bounded Nekotia ABI:
// whole-map unmap, no private/execute/fixed mapping, and shrink only when
// no lease (including an inherited or in-flight map) survives.
enum { SH_PAGE=4096, SH_BYTES=2*SH_PAGE, SH_WAIT_MS=5000, SH_ROUNDS=8 };
static int shared_file(const char *name,size_t size) {
    int fd=memfd_create(name,MFD_CLOEXEC);
    if (fd>=0 && ftruncate(fd,(off_t)size)<0) {
        int saved=errno; close(fd); errno=saved; return -1;
    }
    return fd;
}

static int rejected_map(int fd,size_t n,int prot,int flags,off_t offset,int expected) {
    void *p=mmap(NULL,n,prot,flags,fd,offset);
    if (p!=MAP_FAILED) { munmap(p,n); errno=0; return 0; }
    return errno==expected;
}

static void shared_map_rejections(void) {
    int fd=shared_file("shared-map-rollback",SH_PAGE);
    if (fd<0) { check(0,"shared mapping fixture"); return; }
    int ok=rejected_map(fd,SH_PAGE,PROT_READ,MAP_PRIVATE,0,EOPNOTSUPP) &&
           rejected_map(fd,SH_PAGE,PROT_NONE,MAP_SHARED,0,EOPNOTSUPP) &&
           rejected_map(fd,SH_PAGE,PROT_READ|PROT_EXEC,MAP_SHARED,0,EOPNOTSUPP) &&
           rejected_map(fd,SH_PAGE,PROT_READ,MAP_SHARED,SH_PAGE,EINVAL);
    check(ok,"native shared mapping rejects private/no-access/execute/offset requests");
    // Measure the precise two-page gap first, then shrink to one page.
    // The failed two-page map must roll its first PTE and lease back.
    uint8_t *p=ftruncate(fd,SH_BYTES)==0?
        mmap(NULL,SH_BYTES,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0):MAP_FAILED;
    uintptr_t gap=(uintptr_t)p;
    ok=p!=MAP_FAILED && munmap(p,SH_BYTES)==0 && ftruncate(fd,SH_PAGE)==0;
    if (ok) ok=rejected_map(fd,SH_BYTES,PROT_READ|PROT_WRITE,MAP_SHARED,0,EINVAL) &&
               ftruncate(fd,0)==0 && ftruncate(fd,SH_BYTES)==0;
    if (ok) {
        p=mmap(NULL,SH_BYTES,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        ok=p!=MAP_FAILED && (uintptr_t)p==gap;
        if (p!=MAP_FAILED) {
            int zero=!p[0] && !p[SH_PAGE-1] && !p[SH_PAGE] && !p[SH_BYTES-1];
            ok=munmap(p,SH_BYTES)==0 && zero && ok;
        }
    }
    if (ok) puts("linuxtest: native shared second-page rollback and same-gap remap verified");
    check(ok,"shared mapping second-page failure rolls back lease and permits same-gap remap");
    close(fd);
}

static int byte_send(int fd,char token) { return write(fd,&token,1)==1; }
static int byte_wait(int fd,char token) {
    struct pollfd p={fd,POLLIN,0};
    char got;
    return poll(&p,1,SH_WAIT_MS)==1 && (p.revents&POLLIN) && read(fd,&got,1)==1 && got==token;
}

// Wait only for our own fixture child, with an explicit deadline. A timed
// out child must not remain alive with its test mapping or borrowed stack.
static int wait_fixture(pid_t pid,int expected) {
    if (pid<=0) return 0;
    for (int waited=0;waited<SH_WAIT_MS;waited+=10) {
        int status;
        pid_t r=waitpid(pid,&status,WNOHANG);
        if (r==pid) {
            if (!WIFEXITED(status) || WEXITSTATUS(status)!=expected) {
                printf("  shared mapping child status=%#x (expected exit %d)\n",status,expected);
                return 0;
            }
            return 1;
        }
        if (r<0) return 0;
        struct timespec pause={0,10*1000*1000};
        nanosleep(&pause,NULL);
    }
    kill(pid,SIGKILL);
    waitpid(pid,NULL,0);
    errno=ETIMEDOUT;
    return 0;
}

static int exact_fd_io(int fd,uint8_t *data,size_t n,int writing) {
    while (n) {
        ssize_t got=writing ? write(fd,data,n) : read(fd,data,n);
        if (got<=0) return 0;
        data+=(size_t)got;n-=(size_t)got;
    }
    return 1;
}

// Make a disposable copy of the project's existing ELF dyntest and replace
// only its PT_INTERP string. A missing interpreter makes exec fail *after*
// loading the candidate image, rather than failing the initial open/ELF
// check. No original file changes; no code is authored or altered.
static int late_exec_fixture(char path[]) {
    static const char absent[]="/__neko_missing_interp";
    int src=-1,dst=-1,ok=0;
    uint8_t *image=NULL;
    struct stat st;
    if (access(absent,F_OK)!=-1 || errno!=ENOENT) goto done;
    src=open("/bin/dyntest",O_RDONLY);
    if (src<0 || fstat(src,&st)<0 || st.st_size<(off_t)sizeof(Elf64_Ehdr) || st.st_size>65536) goto done;
    size_t size=(size_t)st.st_size;
    image=malloc(size);
    if (!image || !exact_fd_io(src,image,size,0)) goto done;
    Elf64_Ehdr eh; memcpy(&eh,image,sizeof(eh));
    if (memcmp(eh.e_ident,ELFMAG,SELFMAG) || eh.e_ident[EI_CLASS]!=ELFCLASS64 ||
        eh.e_ident[EI_DATA]!=ELFDATA2LSB || eh.e_machine!=EM_X86_64 ||
        eh.e_phentsize!=sizeof(Elf64_Phdr) || !eh.e_phnum ||
        eh.e_phoff>size || eh.e_phnum>(size-eh.e_phoff)/sizeof(Elf64_Phdr)) goto done;
    unsigned matches=0;
    for (unsigned i=0;i<eh.e_phnum;++i) {
        Elf64_Phdr ph;
        memcpy(&ph,image+eh.e_phoff+(size_t)i*sizeof(ph),sizeof(ph));
        if (ph.p_type!=PT_INTERP) continue;
        if (++matches!=1 || ph.p_offset>size || ph.p_filesz>size-ph.p_offset ||
            ph.p_filesz<sizeof(absent) || ph.p_filesz>64 ||
            image[ph.p_offset]!='/' || image[ph.p_offset+ph.p_filesz-1]!=0) goto done;
        memset(image+ph.p_offset,0,(size_t)ph.p_filesz);
        memcpy(image+ph.p_offset,absent,sizeof(absent));
    }
    if (matches!=1) goto done;
    dst=mkstemp(path);
    if (dst<0) goto done;
    ok=exact_fd_io(dst,image,size,1) && fchmod(dst,0700)==0;
done:
    if (src>=0) close(src);
    if (dst>=0 && close(dst)<0) ok=0;
    if (dst>=0 && !ok) unlink(path);
    free(image);
    return ok;
}

static void shared_map_inheritance(void) {
    int source=-1,owner=-1,replacement=-1,cmd[2]={-1,-1},reply[2]={-1,-1};
    int fixture=0,ok=0;
    char exec_path[]="/tmp/neko-mapping-exec-XXXXXX";
    volatile uint8_t *old=MAP_FAILED,*fresh=MAP_FAILED;
    pid_t child=-1;
    const char *stage="prepare late exec";
    // The protocol owns its child and all files. A broken pipe is an
    // explicit failure, not an uncontrolled signal terminating the test.
    void (*prev_sigpipe)(int)=signal(SIGPIPE,SIG_IGN);
#define SH_REQUIRE(test,where) do { stage=(where); if (!(test)) goto done; } while(0)
    SH_REQUIRE(prev_sigpipe!=SIG_ERR,"fixture SIGPIPE handling");
    SH_REQUIRE((fixture=late_exec_fixture(exec_path)),"prepare missing-interpreter ELF fixture");
    SH_REQUIRE((source=shared_file("shared-original",SH_BYTES))>=0 &&
               (owner=dup(source))>=0,"create original shared backing and independent FD");
    old=mmap(NULL,SH_BYTES,PROT_READ|PROT_WRITE,MAP_SHARED,source,0);
    SH_REQUIRE(old!=MAP_FAILED && !old[0] && !old[SH_BYTES-1],"map original two shared pages");
    old[0]=0x43;old[SH_BYTES-1]=0x91;
    SH_REQUIRE(close(source)==0,"close source descriptor with live map");source=-1;
    SH_REQUIRE(ftruncate(owner,SH_PAGE)==-1 && errno==EBUSY,"shrink denied while mapping live");
    SH_REQUIRE(ftruncate(owner,3*SH_PAGE)==0 && old[0]==0x43 && old[SH_BYTES-1]==0x91,"grow preserves backing");
    SH_REQUIRE(munmap((void*)old,SH_PAGE)==-1 && errno==EINVAL &&
               munmap((void*)old,0)==-1 && errno==EINVAL,"reject partial and zero shared unmap");
    SH_REQUIRE(old[0]==0x43 && old[SH_BYTES-1]==0x91,"invalid unmap preserved old map");
    SH_REQUIRE(pipe(cmd)==0 && pipe(reply)==0,"fixture pipes");
    child=fork();
    SH_REQUIRE(child>=0,"fork inherited mapping");
    if (!child) {
        close(cmd[1]);close(reply[0]);close(owner);
        if (old[0]!=0x43 || old[SH_BYTES-1]!=0x91) _exit(71);
        char *args[]={exec_path,NULL};
        if (execve(exec_path,args,environ)!=-1 || errno!=ENOMEM) _exit(72);
        // Actual candidate image failed to load its missing interpreter.
        // Old mapped PTEs, owner and pipes must still be usable.
        if (old[0]!=0x43 || old[SH_BYTES-1]!=0x91 || !byte_send(reply[1],'r') ||
            !byte_wait(cmd[0],'g')) _exit(73);
        if (old[0]!=0x43 || old[SH_BYTES-1]!=0x91) _exit(74);
        old[0]=0x76;
        if (munmap((void*)old,SH_BYTES)<0 || !byte_send(reply[1],'u') ||
            !byte_wait(cmd[0],'x')) _exit(75);
        _exit(0);
    }
    close(cmd[0]);cmd[0]=-1;close(reply[1]);reply[1]=-1;
    SH_REQUIRE(byte_wait(reply[0],'r'),"child retained mapping after late exec failure");
    uintptr_t old_address=(uintptr_t)old;
    SH_REQUIRE(munmap((void*)old,SH_BYTES)==0,"parent exact whole unmap");old=MAP_FAILED;
    SH_REQUIRE(ftruncate(owner,SH_PAGE)==-1 && errno==EBUSY,"shrink denied by child's inherited mapping alone");
    SH_REQUIRE((replacement=shared_file("shared-replacement",SH_BYTES))>=0,"create separate replacement backing");
    fresh=mmap(NULL,SH_BYTES,PROT_READ|PROT_WRITE,MAP_SHARED,replacement,0);
    SH_REQUIRE(fresh!=MAP_FAILED && (uintptr_t)fresh==old_address && !fresh[0] && !fresh[SH_BYTES-1],
               "safe same-gap replacement, distinct zeroed backing");
    fresh[0]=0x29;fresh[SH_BYTES-1]=0x57;
    SH_REQUIRE(byte_send(cmd[1],'g') && byte_wait(reply[0],'u'),"child old mapping verified and explicitly unmapped");
    uint8_t old_data=0;
    SH_REQUIRE(pread(owner,&old_data,1,0)==1 && old_data==0x76 &&
               fresh[0]==0x29 && fresh[SH_BYTES-1]==0x57,"old and replacement bytes independent");
    SH_REQUIRE(waitpid(child,NULL,WNOHANG)==0,"child still alive after explicitly dropping map");
    SH_REQUIRE(ftruncate(owner,SH_PAGE)==0,"shrink succeeds after last inherited unmap");
    SH_REQUIRE(byte_send(cmd[1],'x'),"allow child exit");
    stage="child exit after inherited unmap";
    ok=wait_fixture(child,0);child=-1;
done:
    if (!ok) printf("  shared mapping lifecycle: %s (errno %d)\n",stage,errno);
    if (cmd[0]>=0) close(cmd[0]);
    if (cmd[1]>=0) close(cmd[1]);
    if (reply[0]>=0) close(reply[0]);
    if (reply[1]>=0) close(reply[1]);
    if (child>0) wait_fixture(child,0);
    if (old!=MAP_FAILED && munmap((void*)old,SH_BYTES)<0) ok=0;
    if (fresh!=MAP_FAILED && munmap((void*)fresh,SH_BYTES)<0) ok=0;
    if (source>=0) close(source);
    if (owner>=0) close(owner);
    if (replacement>=0) close(replacement);
    if (fixture) unlink(exec_path);
    if (prev_sigpipe!=SIG_ERR) signal(SIGPIPE,prev_sigpipe);
#undef SH_REQUIRE
    if (ok) puts("linuxtest: native shared lease survived source close, fork, late exec failure and independent remap; last unmap released backing");
    check(ok,"native shared lease: close, exact unmap, fork, late failed exec, separate same-gap backing and last unmap");
}

static void shared_map_exit(void) {
    for (int with_exec=0;with_exec<2;++with_exec) {
        int fd=shared_file("shared-exit",SH_PAGE);
        volatile uint8_t *map=fd>=0?mmap(NULL,SH_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0):MAP_FAILED;
        if (map==MAP_FAILED) { if (fd>=0) close(fd);check(0,"shared exit mapping");return; }
        map[0]=0x4c;
        // In one round the child exits with a still-live inherited mapping.
        // In the other a true exec retires its old image, then it exits.
        // Parent keeps its own map until the child has finished in both.
        pid_t child=fork();
        if (!child) {
            if (map[0]!=0x4c) _exit(76);
            if (!with_exec) _exit(42);
            char *args[]={"/bin/linuxtest","exit-with","42",NULL};
            execve(args[0],args,environ);
            _exit(77);
        }
        int ok=wait_fixture(child,42);
        ok=(ftruncate(fd,0)==-1 && errno==EBUSY) && ok;
        ok=munmap((void*)map,SH_PAGE)==0 && ok;
        ok=ftruncate(fd,0)==0 && ok;
        close(fd);
        if (ok) printf("linuxtest: child %s retired inherited shared lease; final shrink verified\n",
                       with_exec?"exec/exit":"exit");
        check(ok,with_exec?"successful exec/exit retires inherited leases; final unmap releases backing":
                           "child exit with inherited live map retires lease; final unmap releases backing");
    }
}

struct shared_worker { atomic_uint *go; atomic_uint *ready; atomic_uint *active; atomic_uint *proceed; unsigned id,round; int error; const char *stage; };
static void *shared_map_worker(void *arg) {
    struct shared_worker *w=arg;
    int fd=shared_file("shared-thread",SH_PAGE);
    volatile uint8_t *p=MAP_FAILED;
    if (fd<0) { w->stage="memfd";w->error=errno; }
    atomic_fetch_add_explicit(w->ready,1,memory_order_release);
    while (!atomic_load_explicit(w->go,memory_order_acquire)) sched_yield();
    if (fd>=0) for (w->round=0;w->round<SH_ROUNDS;++w->round) {
        uint8_t value=(uint8_t)(20+w->id*40+w->round);
        w->stage="map";
        p=mmap(NULL,SH_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if (p==MAP_FAILED) { w->error=errno; break; }
        p[0]=p[SH_PAGE-1]=value;
        if (w->round==0) {
            // Force the first fork to observe genuine active mapping
            // leases. Further fork/map/unmap overlap is opportunistic.
            atomic_fetch_add_explicit(w->active,1,memory_order_release);
            while (!atomic_load_explicit(w->proceed,memory_order_acquire)) sched_yield();
        }
        sched_yield();
        w->stage="own contents / busy resize";
        if (p[0]!=value || p[SH_PAGE-1]!=value) { w->error=EIO; break; }
        if (ftruncate(fd,0)!=-1 || errno!=EBUSY) { w->error=errno; break; }
        w->stage="unmap / release";
        if (munmap((void*)p,SH_PAGE)<0) { w->error=errno; break; }
        p=MAP_FAILED;
        // Another real fork may have inherited this transient mapping
        // before its local unmap. EBUSY is correct until that child exits.
        int shrunk=0;
        for (unsigned waited=0;waited<SH_WAIT_MS;waited+=10) {
            if (ftruncate(fd,0)==0) { shrunk=1;break; }
            if (errno!=EBUSY) break;
            struct timespec pause={0,10*1000*1000};
            nanosleep(&pause,NULL);
        }
        if (!shrunk || ftruncate(fd,SH_PAGE)<0) { w->error=errno;break; }
        w->stage=NULL;
    }
    if (p!=MAP_FAILED) munmap((void*)p,SH_PAGE);
    if (fd>=0) close(fd);
    return NULL;
}
static void concurrent_shared_maps(void) {
    int stable=shared_file("stable-inherited",SH_PAGE);
    volatile uint8_t *map=stable>=0?mmap(NULL,SH_PAGE,PROT_READ|PROT_WRITE,MAP_SHARED,stable,0):MAP_FAILED;
    if (map==MAP_FAILED) { if (stable>=0) close(stable);check(0,"shared SMP stable map");return; }
    map[0]=0x38;map[SH_PAGE-1]=0xb1;
    atomic_uint go=0,ready=0,active=0,proceed=0;
    struct shared_worker workers[2]={{.go=&go,.ready=&ready,.active=&active,.proceed=&proceed,.id=0},
                                     {.go=&go,.ready=&ready,.active=&active,.proceed=&proceed,.id=1}};
    pthread_t threads[2];
    unsigned started=0;
    for (;started<2;++started) if (pthread_create(&threads[started],NULL,shared_map_worker,&workers[started])) break;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME,&deadline);deadline.tv_sec+=10;
    int ok=started==2;
    while (atomic_load_explicit(&ready,memory_order_acquire)<started) {
        struct timespec now;clock_gettime(CLOCK_REALTIME,&now);
        if (now.tv_sec>=deadline.tv_sec) { ok=0;break; }
        sched_yield();
    }
    atomic_store_explicit(&go,1,memory_order_release);
    while (ok && atomic_load_explicit(&active,memory_order_acquire)<started) {
        struct timespec now;clock_gettime(CLOCK_REALTIME,&now);
        if (now.tv_sec>=deadline.tv_sec) { ok=0;break; }
        sched_yield();
    }
    if (ok) {
        pid_t child=fork();
        if (!child) _exit(map[0]==0x38 && map[SH_PAGE-1]==0xb1 ? 0 : 78);
        ok=wait_fixture(child,0);
    }
    atomic_store_explicit(&proceed,1,memory_order_release);
    if (ok) for (unsigned i=0;i<2;++i) {
        // Child accesses only the stable, deliberately inherited map;
        // worker maps may have changed before or after each real fork.
        pid_t child=fork();
        if (!child) _exit(map[0]==0x38 && map[SH_PAGE-1]==0xb1 ? 0 : 78);
        if (!wait_fixture(child,0)) { ok=0;break; }
    }
    for (unsigned i=0;i<started;++i) {
        int e=pthread_timedjoin_np(threads[i],NULL,&deadline);
        if (e) {
            printf("  FAIL shared SMP: worker %u join error %d\n",i,e);fflush(stdout);_Exit(1);
        }
        if (workers[i].stage) {
            printf("  shared SMP worker %u round %u: %s (errno %d)\n",i,workers[i].round,
                   workers[i].stage,workers[i].error);ok=0;
        }
    }
    ok=(map[0]==0x38 && map[SH_PAGE-1]==0xb1) && ok;
    ok=munmap((void*)map,SH_PAGE)==0 && ok;
    ok=ftruncate(stable,0)==0 && ok;
    close(stable);
    if (ok) puts("linuxtest: native shared SMP maps and real fork of stable backing verified");
    check(ok,"SMP shared maps: distinct worker backing, bounded map/unmap and real fork of stable inherited map");
}

// Ordinary, process-owned descriptor transactions only. Expected failures
// never use numbers copied out by a failed syscall. We compare a fresh
// duplicate of our own harmless File to a previously measured free slot.
static int next_owned_slot(int source) {
    int fd=dup(source);
    if (fd>=0 && close(fd)<0) return -1;
    return fd;
}

static int no_descriptor_leak(int source,int expected) {
    return expected>=0 && next_owned_slot(source)==expected;
}

static int fill_owned_slots(int source,int slots[64],unsigned *count) {
    *count=0;
    while (*count<64) {
        int fd=dup(source);
        if (fd<0) return errno==EMFILE;
        slots[(*count)++]=fd;
    }
    return 0; // bounded native table, never allocate more than our fixture
}

static void close_owned_slots(int slots[64],unsigned count) {
    while (count) close(slots[--count]);
}

static int pair_flags(int fd) {
    int flags=fcntl(fd,F_GETFL);
    return flags>=0 && (flags&O_NONBLOCK) && fcntl(fd,F_GETFD)==FD_CLOEXEC;
}

static void pair_output_transactions(void) {
    int own=open("/dev/null",O_RDONLY|O_CLOEXEC),ok=0;
    uint8_t *pages=MAP_FAILED;
    if (own<0) { check(0,"pair reservation fixture");return; }
    int expected=next_owned_slot(own);
    pages=mmap(NULL,SH_BYTES,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (pages!=MAP_FAILED && expected>=0) {
        int *out=(int*)(pages+SH_PAGE);
        int *cross=out-1;
        cross[0]=-91;out[0]=-92;out[1]=-93;
        if (mprotect(out,SH_PAGE,PROT_READ)==0) {
            ok=pipe2(cross,O_CLOEXEC|O_NONBLOCK)==-1 && errno==EFAULT &&
                cross[0]==-91 && cross[1]==-92 && no_descriptor_leak(own,expected);
            check(ok,"pipe2 rejects protected pair output without publishing any FD");
            // socketpair has actual output copy after reserving; a failed
            // cross-page copy may have modified its writable prefix. Do not
            // interpret that prefix as a descriptor, only check our next dup.
            ok=socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0,cross)==-1 &&
                errno==EFAULT && out[0]==-92 && no_descriptor_leak(own,expected);
            check(ok,"socketpair protected partial copyout rolls back both ordinary FDs");
            ok=socketpair(AF_UNIX,SOCK_STREAM,0,out)==-1 && errno==EFAULT &&
                out[0]==-92 && out[1]==-93 && no_descriptor_leak(own,expected);
            check(ok,"socketpair read-only output leaves no allocated descriptors");
        } else check(0,"pair fixture page protection");
        munmap(pages,SH_BYTES);
    } else {
        check(0,"pair protected-output fixture allocation");
        if (pages!=MAP_FAILED) munmap(pages,SH_BYTES);
    }

    int owned[64];unsigned count=0;
    ok=fill_owned_slots(own,owned,&count) && count>0;
    if (ok) {
        int hole=owned[--count];close(hole);
        int out[2]={-91,-92};
        ok=pipe2(out,O_CLOEXEC)==-1 && errno==EMFILE && out[0]==-91 && out[1]==-92 &&
           no_descriptor_leak(own,hole);
        check(ok,"one free slot: pipe pair reservation fails atomically");
        ok=socketpair(AF_UNIX,SOCK_STREAM,0,out)==-1 && errno==EMFILE &&
           out[0]==-91 && out[1]==-92 && no_descriptor_leak(own,hole);
        check(ok,"one free slot: socketpair reservation fails atomically");
    } else check(0,"bounded ordinary slot fixture reaches EMFILE");
    close_owned_slots(owned,count);

    int pair[2];
    char got=0;
    ok=pipe2(pair,O_CLOEXEC|O_NONBLOCK)==0;
    if (ok) {
        ok=pair_flags(pair[0]) && pair_flags(pair[1]) && write(pair[1],"p",1)==1 &&
            read(pair[0],&got,1)==1 && got=='p';
        close(pair[0]);close(pair[1]);
    }
    check(ok,"pipe2 commits both usable FDs and final CLOEXEC/nonblock flags");
    ok=socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0,pair)==0;
    if (ok) {
        ok=pair_flags(pair[0]) && pair_flags(pair[1]) && write(pair[0],"s",1)==1 &&
            read(pair[1],&got,1)==1 && got=='s';
        close(pair[0]);close(pair[1]);
    }
    check(ok,"socketpair commits both usable FDs and final flags");
    close(own);
}

union rights_buffer {
    struct cmsghdr aligned;
    unsigned char bytes[CMSG_SPACE(2*sizeof(int))];
};

static ssize_t send_owned_rights(int sock,const int *fds,unsigned n,char tag,int malformed) {
    union rights_buffer c={0};
    struct iovec io={&tag,1};
    struct msghdr msg={.msg_iov=&io,.msg_iovlen=1,.msg_control=c.bytes,
                       .msg_controllen=CMSG_LEN(n*sizeof(int))};
    struct cmsghdr *h=CMSG_FIRSTHDR(&msg);
    h->cmsg_level=SOL_SOCKET;h->cmsg_type=SCM_RIGHTS;
    h->cmsg_len=CMSG_LEN(n*sizeof(int))-(malformed?1u:0u);
    memcpy(CMSG_DATA(h),fds,n*sizeof(int));
    return sendmsg(sock,&msg,0);
}

static int checked_one_right(struct msghdr *m,size_t capacity,int wanted_flags,char expected) {
    if (m->msg_controllen<CMSG_LEN(sizeof(int)) || m->msg_controllen>capacity ||
        m->msg_flags!=wanted_flags) return 0;
    struct cmsghdr *h=CMSG_FIRSTHDR(m);
    if (!h || h->cmsg_level!=SOL_SOCKET || h->cmsg_type!=SCM_RIGHTS ||
        h->cmsg_len!=CMSG_LEN(sizeof(int))) return 0;
    int fd;memcpy(&fd,CMSG_DATA(h),sizeof(fd));
    char got=0;
    // The descriptor was returned by a successful receive from our own
    // paired endpoints. It must name our harmless memfd.
    int ok=fd>=0 && fcntl(fd,F_GETFD)==FD_CLOEXEC && pread(fd,&got,1,0)==1 && got==expected;
    if (fd>=0) close(fd);
    return ok;
}

static struct msghdr receive_header(struct iovec *io,void *control,size_t capacity) {
    struct msghdr m={.msg_iov=io,.msg_iovlen=1,.msg_control=control,.msg_controllen=capacity};
    return m;
}

static void owned_scm_transactions(void) {
    int fds[2]={shared_file("scm-fixture-a",1),shared_file("scm-fixture-b",1)},sv[2]={-1,-1};
    if (fds[0]<0 || fds[1]<0 || pwrite(fds[0],"A",1,0)!=1 || pwrite(fds[1],"B",1,0)!=1 ||
        socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0,sv)<0) {
        check(0,"owned SCM fixture");goto done;
    }
    union rights_buffer c={0};
    char byte=0;
    struct iovec io={&byte,1};
    int slot=next_owned_slot(fds[0]);
    struct msghdr m=receive_header(&io,c.bytes,sizeof(c.bytes));
    int ok=slot>=0 && send_owned_rights(sv[0],fds,1,'P',0)==1 &&
        recvmsg(sv[1],&m,MSG_PEEK|MSG_CMSG_CLOEXEC)==1 && byte=='P' &&
        m.msg_controllen==0 && m.msg_flags==MSG_CTRUNC && no_descriptor_leak(fds[0],slot);
    check(ok,"SCM MSG_PEEK reports omitted own descriptor and keeps queued message");
    m=receive_header(&io,c.bytes,sizeof(c.bytes));byte=0;
    ok=recvmsg(sv[1],&m,MSG_CMSG_CLOEXEC)==1 && byte=='P' &&
        checked_one_right(&m,sizeof(c.bytes),0,'A') && no_descriptor_leak(fds[0],slot);
    check(ok,"actual SCM receive after peek commits own File and CLOEXEC");

    size_t short_capacity=CMSG_LEN(sizeof(int));
    m=receive_header(&io,c.bytes,short_capacity);byte=0;
    ok=send_owned_rights(sv[0],fds,2,'T',0)==1 &&
        recvmsg(sv[1],&m,MSG_CMSG_CLOEXEC)==1 && byte=='T' &&
        m.msg_controllen==short_capacity && checked_one_right(&m,short_capacity,MSG_CTRUNC,'A') &&
        no_descriptor_leak(fds[0],slot);
    check(ok,"SCM short CMSG_LEN returns only fitting prefix with CTRUNC");

    m=receive_header(&io,NULL,0);byte=0;
    ok=send_owned_rights(sv[0],fds,1,'N',0)==1 &&
        recvmsg(sv[1],&m,0)==1 && byte=='N' && m.msg_controllen==0 &&
        m.msg_flags==MSG_CTRUNC && no_descriptor_leak(fds[0],slot);
    check(ok,"SCM no control buffer drops own attachment with explicit CTRUNC");

    m=receive_header(&io,NULL,0);
    ok=send_owned_rights(sv[0],fds,1,'M',1)==-1 && errno==EINVAL &&
        recvmsg(sv[1],&m,MSG_DONTWAIT)==-1 && errno==EAGAIN;
    check(ok,"SCM malformed standard control length rejected without queuing a message");

    int owned[64];unsigned count=0;
    ok=fill_owned_slots(fds[0],owned,&count) && count>0;
    if (ok) {
        int hole=owned[--count];close(hole);
        m=receive_header(&io,c.bytes,sizeof(c.bytes));byte=0;
        ok=send_owned_rights(sv[0],fds,2,'F',0)==1 &&
            recvmsg(sv[1],&m,MSG_CMSG_CLOEXEC)==1 && byte=='F' &&
            checked_one_right(&m,sizeof(c.bytes),MSG_CTRUNC,'A') && no_descriptor_leak(fds[0],hole);
        check(ok,"SCM one available slot commits only own fitting FD prefix");
    } else check(0,"SCM bounded ordinary descriptor table fixture");
    close_owned_slots(owned,count);

    // Three deterministic user-output failures on our own pages. These
    // consume the ordinary message; no byte replay or authority is claimed.
    uint8_t *page=mmap(NULL,SH_PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (page==MAP_FAILED) check(0,"SCM read-only buffers");
    else {
        for (unsigned phase=0;phase<3;++phase) {
            if (mprotect(page,SH_PAGE,PROT_READ|PROT_WRITE)<0) { check(0,"SCM restore fixture page");break; }
            memset(page,0x5a,SH_PAGE);
            io.iov_base=phase==1?(void*)(page+128):&byte;
            m=receive_header(&io,phase==0?page+128:c.bytes,sizeof(c.bytes));
            struct msghdr *out=&m;
            if (phase==2) { memcpy(page,&m,sizeof(m));out=(struct msghdr*)page; }
            if (mprotect(page,SH_PAGE,PROT_READ)<0) { check(0,"SCM protect fixture page");break; }
            slot=next_owned_slot(fds[0]);
            // Pinned musl recvmsg copies its temporary msghdr back to the
            // caller after the syscall. Test the native protected-header
            // EFAULT directly, not a subsequent libc userspace write.
            ok=slot>=0 && send_owned_rights(sv[0],fds,1,'X',0)==1 &&
                (phase==2 ? syscall(SYS_recvmsg,sv[1],out,MSG_CMSG_CLOEXEC) :
                            recvmsg(sv[1],out,MSG_CMSG_CLOEXEC))==-1 && errno==EFAULT &&
                page[128]==0x5a && no_descriptor_leak(fds[0],slot);
            io.iov_base=&byte;
            m=receive_header(&io,NULL,0);
            ok=recvmsg(sv[1],&m,MSG_DONTWAIT)==-1 && errno==EAGAIN && ok;
            check(ok,phase==0?"SCM protected control output rolls back unpublished own File":
                     phase==1?"SCM protected data output rolls back unpublished own File":
                              "SCM protected header output rolls back unpublished own File");
        }
        munmap(page,SH_PAGE);
    }
done:
    for (unsigned i=0;i<2;++i) { if (fds[i]>=0) close(fds[i]);if (sv[i]>=0) close(sv[i]); }
}

static void owned_accept_transaction(void) {
    int listener=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0),client=-1,accepted=-1;
    uint8_t *page=MAP_FAILED;
    struct sockaddr_un addr={.sun_family=AF_UNIX};
    static const char label[]="neko-owned-accept";
    memcpy(addr.sun_path+1,label,sizeof(label)-1);
    socklen_t length=(socklen_t)(offsetof(struct sockaddr_un,sun_path)+sizeof(label));
    int ok=listener>=0 && bind(listener,(struct sockaddr*)&addr,length)==0 && listen(listener,2)==0;
    if (!ok) goto done;
    client=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    ok=client>=0 && connect(client,(struct sockaddr*)&addr,length)==0;
    if (!ok) goto done;
    page=mmap(NULL,SH_PAGE,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (page==MAP_FAILED) { ok=0;goto done; }
    page[0]=0x5a;int slot=next_owned_slot(listener);socklen_t cap=sizeof(addr);
    ok=slot>=0 && mprotect(page,SH_PAGE,PROT_READ)==0 &&
        accept4(listener,(struct sockaddr*)page,&cap,SOCK_CLOEXEC|SOCK_NONBLOCK)==-1 &&
        errno==EFAULT && page[0]==0x5a && no_descriptor_leak(listener,slot);
    close(client);client=-1;
    if (!ok) goto done;
    client=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
    ok=client>=0 && connect(client,(struct sockaddr*)&addr,length)==0;
    if (!ok) goto done;
    accepted=accept4(listener,NULL,NULL,SOCK_CLOEXEC|SOCK_NONBLOCK);
    char byte=0;
    ok=accepted>=0 && pair_flags(accepted) && write(client,"a",1)==1 &&
        read(accepted,&byte,1)==1 && byte=='a';
done:
    if (page!=MAP_FAILED) munmap(page,SH_PAGE);
    if (accepted>=0) close(accepted);
    if (client>=0) close(client);
    if (listener>=0) close(listener);
    check(ok,"AF_UNIX accept protected output rolls back and later ordinary accept succeeds");
}

// Only genuine, process-owned eventfds/pipes below. Membership is keyed
// by the registered numeric fd plus its open File description; neither
// a duplicated live alias nor numeric-slot reuse is a new identity match.
static int epoll_has_exact(int ep,uint64_t a,uint64_t b,unsigned count) {
    struct epoll_event ready[4];
    int n=epoll_wait(ep,ready,4,0);
    if (n!=(int)count) return 0;
    unsigned seen=0;
    for (int i=0;i<n;++i) {
        if (!(ready[i].events&EPOLLIN)) return 0;
        if (ready[i].data.u64==a) { if (seen&1) return 0;seen|=1; }
        else if (count==2 && ready[i].data.u64==b) { if (seen&2) return 0;seen|=2; }
        else return 0;
    }
    return seen==(count==2?3u:count==1?1u:0u);
}

static int eventfd_value(int fd,uint64_t wanted) {
    uint64_t got=0;
    return read(fd,&got,sizeof(got))==(ssize_t)sizeof(got) && got==wanted;
}

static void epoll_file_identity(void) {
    int ep=-1,ep_alias=-1,original=-1,alias=-1,replacement=-1,other=-1,regular=-1;
    int pipefd[2]={-1,-1},ok=0;
    char path[]="/tmp/neko-epoll-file-XXXXXX";
    const char *stage="setup";
    uint64_t one=1;
    void (*previous)(int)=signal(SIGPIPE,SIG_IGN);
    struct epoll_event ev={.events=EPOLLIN,.data.u64=11},out;
    struct pollfd peek={.events=POLLIN};
#define EP_REQUIRE(test,where) do { stage=(where); if (!(test)) goto done; } while (0)
    EP_REQUIRE(previous!=SIG_ERR,"own SIGPIPE handling");
    EP_REQUIRE((ep=epoll_create1(EPOLL_CLOEXEC))>=0 &&
               (original=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK))>=0 &&
               (alias=dup(original))>=0,"create actual ordinary epoll and target aliases");
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_ADD,original,&ev)==0 &&
               epoll_ctl(ep,EPOLL_CTL_ADD,original,&ev)==-1 && errno==EEXIST,"same numeric and File duplicate add");
    ev.data.u64=12;
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_ADD,alias,&ev)==0,"distinct numeric alias of same File");
    EP_REQUIRE(write(alias,&one,sizeof(one))==(ssize_t)sizeof(one),"signal original actual eventfd");
    peek.fd=ep;
    EP_REQUIRE(poll(&peek,1,0)==1 && (peek.revents&POLLIN) &&
               epoll_has_exact(ep,11,12,2) && eventfd_value(alias,1),"real epoll File poll readiness, both alias keys");
    peek.revents=0;
    EP_REQUIRE(poll(&peek,1,0)==0 && epoll_has_exact(ep,0,0,0),"drain watched event");

    int old_number=original;
    EP_REQUIRE(close(original)==0,"close original numeric slot; alias still live");original=-1;
    replacement=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
    EP_REQUIRE(replacement==old_number,"reuse same slot with our distinct new eventfd");
    ev.data.u64=21;
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_MOD,replacement,&ev)==-1 && errno==ENOENT &&
               epoll_ctl(ep,EPOLL_CTL_DEL,replacement,NULL)==-1 && errno==ENOENT,
               "different File cannot modify or delete old watch");
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_ADD,replacement,&ev)==0,"separate new File at same numeric key");
    EP_REQUIRE(write(alias,&one,sizeof(one))==(ssize_t)sizeof(one) &&
               epoll_has_exact(ep,11,12,2) && eventfd_value(alias,1),"held alias keeps original membership alive");
    EP_REQUIRE(write(replacement,&one,sizeof(one))==(ssize_t)sizeof(one) &&
               epoll_has_exact(ep,21,0,1) && eventfd_value(replacement,1),"separate replacement readiness");
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_DEL,alias,NULL)==0 &&
               epoll_ctl(ep,EPOLL_CTL_DEL,alias,NULL)==-1 && errno==ENOENT,"delete only exact alias watch");
    EP_REQUIRE(write(alias,&one,sizeof(one))==(ssize_t)sizeof(one) &&
               epoll_has_exact(ep,11,0,1),"old numeric registration still reports actual old File");
    // Close the *last* live File alias while ready. The registration
    // disappears automatically, rather than retaining it or reporting
    // readiness of the numeric replacement.
    EP_REQUIRE(close(alias)==0,"final alias close");alias=-1;
    EP_REQUIRE(epoll_has_exact(ep,0,0,0),"last actual File close retired old watch");
    EP_REQUIRE(write(replacement,&one,sizeof(one))==(ssize_t)sizeof(one) &&
               epoll_has_exact(ep,21,0,1) && eventfd_value(replacement,1),"replacement still independently watched");

    ev.events=EPOLLIN|EPOLLONESHOT;ev.data.u64=31;
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_MOD,replacement,&ev)==0 &&
               write(replacement,&one,sizeof(one))==(ssize_t)sizeof(one) &&
               epoll_has_exact(ep,31,0,1),"oneshot readiness");
    peek.revents=0;
    EP_REQUIRE(epoll_has_exact(ep,0,0,0) && poll(&peek,1,0)==0,"oneshot disarms without draining target");
    ev.data.u64=32;
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_MOD,replacement,&ev)==0 &&
               epoll_has_exact(ep,32,0,1) && eventfd_value(replacement,1),"MOD rearm with fresh user data");

    ev.events=EPOLLIN;ev.data.u64=41;
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_MOD,replacement,&ev)==0 && (ep_alias=dup(ep))>=0,"actual epoll duplicate");
    EP_REQUIRE(epoll_ctl(ep,EPOLL_CTL_ADD,ep_alias,&ev)==-1 && errno==EINVAL,"self watch through alias refused");
    EP_REQUIRE((other=epoll_create1(EPOLL_CLOEXEC))>=0 &&
               epoll_ctl(ep,EPOLL_CTL_ADD,other,&ev)==-1 && errno==EPERM,"nested epoll unsupported");
    EP_REQUIRE((regular=mkstemp(path))>=0 &&
               epoll_ctl(ep,EPOLL_CTL_ADD,regular,&ev)==-1 && errno==EPERM,"nonpollable own regular File refused");
    EP_REQUIRE(epoll_wait(ep,&out,0,0)==-1 && errno==EINVAL,"invalid maxevents");
    EP_REQUIRE(close(ep)==0,"retain duplicated epoll File");ep=-1;
    // A real child inherits the still-live epoll File and target. It
    // observes genuine readiness through the same registration; no
    // unrelated or fabricated event data.
    pid_t child=fork();
    EP_REQUIRE(child>=0,"fork inherited own epoll");
    if (!child) {
        int child_ok=write(replacement,&one,sizeof(one))==(ssize_t)sizeof(one) &&
                     epoll_has_exact(ep_alias,41,0,1);
        _exit(child_ok?0:81);
    }
    EP_REQUIRE(wait_fixture(child,0) && epoll_has_exact(ep_alias,41,0,1) &&
               eventfd_value(replacement,1),"fork inherited actual shared watch");
    EP_REQUIRE(close(ep_alias)==0,"last epoll close");ep_alias=-1;
    EP_REQUIRE(write(replacement,&one,sizeof(one))==(ssize_t)sizeof(one) &&
               eventfd_value(replacement,1),"watched target remains usable after epoll close");

    // A watched read endpoint must actually close when its only live fd
    // closes. The remaining ordinary writer then sees EPIPE, proving that
    // readiness membership does not retain the read File indefinitely.
    ev.data.u64=51;
    EP_REQUIRE(pipe2(pipefd,O_CLOEXEC|O_NONBLOCK)==0 &&
               epoll_ctl(other,EPOLL_CTL_ADD,pipefd[0],&ev)==0,"watch sole own pipe reader");
    EP_REQUIRE(close(pipefd[0])==0,"close last reader");pipefd[0]=-1;
    EP_REQUIRE(write(pipefd[1],"x",1)==-1 && errno==EPIPE &&
               epoll_has_exact(other,0,0,0),"last-close retirement: no strong watcher leak/false readiness");
    ok=1;
done:
    if (!ok) printf("  epoll own File lifecycle: %s (errno %d)\n",stage,errno);
    if (ep>=0) close(ep);
    if (ep_alias>=0) close(ep_alias);
    if (original>=0) close(original);
    if (alias>=0) close(alias);
    if (replacement>=0) close(replacement);
    if (other>=0) close(other);
    if (regular>=0) { close(regular);unlink(path); }
    if (pipefd[0]>=0) close(pipefd[0]);
    if (pipefd[1]>=0) close(pipefd[1]);
    if (previous!=SIG_ERR) signal(SIGPIPE,previous);
#undef EP_REQUIRE
    check(ok,"epoll own File identity, alias/reuse, fork, oneshot, real readiness and last-close lifetime");
}

struct empty_epoll_waiter { int ep,ret,error; uint64_t tag; uint32_t events; atomic_uint started; };
static void *empty_epoll_wait(void *arg) {
    struct empty_epoll_waiter *w=arg;
    struct epoll_event out={0};
    atomic_store_explicit(&w->started,1,memory_order_release);
    w->ret=epoll_wait(w->ep,&out,1,3000);
    w->error=w->ret<0?errno:0;
    w->tag=out.data.u64;w->events=out.events;
    return NULL;
}

static void epoll_live_wait(void) {
    int ep=epoll_create1(EPOLL_CLOEXEC),target=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
    if (ep<0 || target<0) { check(0,"epoll empty waiter fixture");goto done; }
    struct empty_epoll_waiter w={.ep=ep,.started=0};
    pthread_t worker;
    if (pthread_create(&worker,NULL,empty_epoll_wait,&w)) { check(0,"start epoll waiter");goto done; }
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME,&deadline);deadline.tv_sec+=5;
    int ok=1;
    while (!atomic_load_explicit(&w.started,memory_order_acquire)) {
        struct timespec now;clock_gettime(CLOCK_REALTIME,&now);
        if (now.tv_sec>=deadline.tv_sec) { ok=0;break; }
        sched_yield();
    }
    // Give the real empty wait a scheduling opportunity before ADD and
    // signaling, without requiring a particular CPU migration/interleave.
    usleep(20000);
    struct epoll_event ev={.events=EPOLLIN,.data.u64=61},out={0};
    uint64_t one=1;
    ok=ok && epoll_ctl(ep,EPOLL_CTL_ADD,target,&ev)==0 &&
       write(target,&one,sizeof(one))==(ssize_t)sizeof(one);
    int joined=pthread_timedjoin_np(worker,NULL,&deadline);
    if (joined) { printf("  FAIL epoll waiter join %d\n",joined);fflush(stdout);_Exit(1); }
    ok=ok && w.ret==1 && w.tag==61 && (w.events&EPOLLIN) && eventfd_value(target,1);
    check(ok,"empty epoll wait wakes on actual ADD and eventfd notification");
    if (!ok) printf("  epoll waiter returned %d (errno %d)\n",w.ret,w.error);
    check(epoll_ctl(ep,EPOLL_CTL_DEL,target,NULL)==0,"remove actual wake fixture");
    struct timespec before,after;
    clock_gettime(CLOCK_MONOTONIC,&before);
    int result=epoll_wait(ep,&out,1,50);
    clock_gettime(CLOCK_MONOTONIC,&after);
    long elapsed=(after.tv_sec-before.tv_sec)*1000+(after.tv_nsec-before.tv_nsec)/1000000;
    check(result==0 && elapsed>=45 && elapsed<1000,"empty epoll finite timeout without false readiness");

    struct sigaction action={0},prior;
    action.sa_handler=on_usr1;sigemptyset(&action.sa_mask);
    int installed=sigaction(SIGUSR1,&action,&prior)==0;
    if (!installed) { check(0,"epoll interrupt signal fixture");goto done; }
    got_signal=0;
    struct interrupter it={.fd=-1,.write_after=0};
    if (!pthread_create(&worker,NULL,interrupt_later,&it)) {
        errno=0;result=epoll_wait(ep,&out,1,1000);
        int saved=errno;pthread_join(worker,NULL);
        check(result==-1 && saved==EINTR && got_signal==SIGUSR1,"empty epoll wait interrupted by own signal");
    } else check(0,"start epoll interrupt helper");
    sigaction(SIGUSR1,&prior,NULL);
done:
    if (ep>=0) close(ep);
    if (target>=0) close(target);
}

// Real ordinary event/timer counters, with bounded thread lifetime.
// All descriptors and buffers are owned by this test process.
struct counter_task {
    int fd,writing,error;
    uint64_t value;
    ssize_t result;
    atomic_uint started,finished;
    atomic_uint *go;
};
static void *counter_operation(void *arg) {
    struct counter_task *t=arg;
    atomic_store_explicit(&t->started,1,memory_order_release);
    if (t->go) while (!atomic_load_explicit(t->go,memory_order_acquire)) sched_yield();
    errno=0;
    t->result=t->writing?write(t->fd,&t->value,sizeof(t->value)):read(t->fd,&t->value,sizeof(t->value));
    t->error=t->result<0?errno:0;
    atomic_store_explicit(&t->finished,1,memory_order_release);
    return NULL;
}
static int counter_started(struct counter_task *t) {
    for (unsigned ms=0;ms<1000;ms+=10) {
        if (atomic_load_explicit(&t->started,memory_order_acquire)) return 1;
        usleep(10000);
    }
    return 0;
}
static void counter_join(pthread_t thread,const char *stage) {
    struct timespec deadline;
    int e=clock_gettime(CLOCK_REALTIME,&deadline);
    if (e) e=errno;
    else {
        deadline.tv_sec+=4;
        e=pthread_timedjoin_np(thread,NULL,&deadline);
    }
    if (e) {
        printf("  FAIL counter %s join: %d\n",stage,e);fflush(stdout);_Exit(1);
    }
}
static int counter_poll_read(int fd,int timeout,uint64_t value) {
    struct pollfd p={fd,POLLIN,0};
    return poll(&p,1,timeout)==1 && (p.revents&POLLIN) && eventfd_value(fd,value);
}
static int counter_poll_ready(int fd,int timeout) {
    struct pollfd p={fd,POLLIN,0};
    return poll(&p,1,timeout)==1 && (p.revents&POLLIN);
}

static void event_counter_transactions(void) {
    int fd=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK),sem=-1,blocking=-1,alias=-1;
    const uint64_t max=UINT64_MAX-1;
    uint64_t in[2]={3,0x7319},out[2]={0,0x9813};
    int ok=fd>=0;
    if (ok) {
        ok=pair_flags(fd) && read(fd,out,sizeof(uint64_t))==-1 && errno==EAGAIN &&
           write(fd,in,sizeof(uint64_t)-1)==-1 && errno==EINVAL &&
           read(fd,out,sizeof(uint64_t)-1)==-1 && errno==EINVAL;
        check(ok,"eventfd nonblocking empty and short-size rejection");
        ok=write(fd,in,sizeof(in))==8 && read(fd,out,sizeof(out))==8 &&
           out[0]==3 && out[1]==0x9813;
        check(ok,"eventfd larger own buffers consume exactly one uint64 value");
        uint64_t invalid=UINT64_MAX,one=1,zero=0;
        ok=write(fd,&invalid,8)==-1 && errno==EINVAL && write(fd,&max,8)==8;
        struct pollfd p={fd,POLLIN|POLLOUT,0};
        ok=ok && poll(&p,1,0)==1 && (p.revents&POLLIN) && !(p.revents&POLLOUT) &&
           write(fd,&one,8)==-1 && errno==EAGAIN && eventfd_value(fd,max);
        p.revents=0;
        ok=ok && poll(&p,1,0)==1 && (p.revents&POLLOUT) && !(p.revents&POLLIN) &&
           write(fd,&zero,8)==8 && read(fd,out,8)==-1 && errno==EAGAIN;
        check(ok,"eventfd bounded nonblocking overflow and real drain/capacity");
    } else check(0,"eventfd fixture create");

    sem=eventfd(2,EFD_CLOEXEC|EFD_NONBLOCK|EFD_SEMAPHORE);
    ok=sem>=0 && eventfd_value(sem,1) && eventfd_value(sem,1) &&
       read(sem,out,8)==-1 && errno==EAGAIN;
    check(ok,"eventfd semaphore consumes exactly one real credit");
    if (sem>=0) close(sem);

    // Two synchronized ordinary nonblocking readers contend for just
    // one actual credit. Exactly one may take it, the other gets EAGAIN.
    if (fd>=0) {
        uint64_t one=1;
        atomic_uint go=0;
        struct counter_task tasks[2]={{.fd=fd,.started=0,.go=&go},{.fd=fd,.started=0,.go=&go}};
        pthread_t readers[2];
        unsigned count=0;
        ok=write(fd,&one,8)==8;
        if (ok) for (;count<2;++count) if (pthread_create(&readers[count],NULL,counter_operation,&tasks[count])) break;
        ok=ok && count==2;
        for (unsigned i=0;i<count;++i) if (!counter_started(&tasks[i])) ok=0;
        atomic_store_explicit(&go,1,memory_order_release);
        for (unsigned i=0;i<count;++i) counter_join(readers[i],"competing eventfd reader");
        unsigned taken=0,empty=0;
        for (unsigned i=0;i<count;++i) {
            if (tasks[i].result==8 && tasks[i].value==1) ++taken;
            if (tasks[i].result==-1 && tasks[i].error==EAGAIN) ++empty;
        }
        check(ok && taken==1 && empty==1 && read(fd,out,8)==-1 && errno==EAGAIN,
              "eventfd two nonblocking readers atomically take only one actual credit");
        close(fd);
    }

    blocking=eventfd(0,EFD_CLOEXEC);
    alias=blocking>=0?dup(blocking):-1;
    ok=alias>=0 && fcntl(alias,F_GETFD)==0 && !(fcntl(alias,F_GETFL)&O_NONBLOCK) &&
       write(blocking,&max,8)==8;
    if (ok) {
        struct counter_task writer={.fd=blocking,.writing=1,.value=1,.started=0};
        pthread_t thread;
        if (pthread_create(&thread,NULL,counter_operation,&writer)) ok=0;
        else {
            ok=counter_started(&writer);
            usleep(20000); // opportunity for the actual full-counter wait
            ok=counter_poll_read(alias,1000,max) && ok;
            counter_join(thread,"blocking eventfd writer");
            ok=ok && writer.result==8 && counter_poll_read(alias,1000,1);
        }
    }
    check(ok,"eventfd blocking overflow writer wakes after actual capacity drain through own alias");
    if (alias>=0) close(alias);
    if (blocking>=0) close(blocking);
}

// Signal interruption includes a later genuine own event/expiration as a
// bounded recovery of a broken wait, so the test never depends on a
// synthetic wake or leaves a sleeping worker holding stack storage.
struct counter_interrupt { int fd,timer,error; };
static void *interrupt_counter(void *arg) {
    struct counter_interrupt *t=arg;
    sigset_t set;sigemptyset(&set);sigaddset(&set,SIGUSR1);
    pthread_sigmask(SIG_BLOCK,&set,NULL);
    usleep(50000);
    if (kill(getpid(),SIGUSR1)<0) t->error=errno;
    usleep(50000);
    if (t->timer) {
        struct itimerspec short_timer={.it_value={.tv_nsec=30000000}};
        if (timerfd_settime(t->fd,0,&short_timer,NULL)<0) t->error=errno;
    } else {
        uint64_t value=7;
        if (write(t->fd,&value,8)!=8) t->error=errno;
    }
    return NULL;
}
static int counter_interrupt_check(int fd,int timer) {
    struct sigaction sa={0},before;
    sa.sa_handler=on_usr1;sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1,&sa,&before)<0) return 0;
    got_signal=0;
    struct counter_interrupt fixture={.fd=fd,.timer=timer,.error=0};
    pthread_t worker;
    int ok=pthread_create(&worker,NULL,interrupt_counter,&fixture)==0;
    if (ok) {
        // Read from the actual empty/disarmed counter with a worker that
        // delivers a real signal and then a real event to allow recovery.
        uint64_t sentinel=0x9a31;
        errno=0;
        ssize_t result=read(fd,&sentinel,8);
        int error=errno;
        counter_join(worker,timer?"timerfd interrupt":"eventfd interrupt");
        ok=result==-1 && error==EINTR && sentinel==0x9a31 &&
           got_signal==SIGUSR1 && !fixture.error &&
           counter_poll_read(fd,1000,timer?1:7);
    }
    sigaction(SIGUSR1,&before,NULL);
    return ok;
}

// Isolate the blocking signal fixture in our own child as well: if a
// broken counter neither handles EINTR nor wakes on the later real event,
// the parent's existing five-second child watchdog records failure.
static int counter_interrupt_bounded(int fd,int timer) {
    pid_t child=fork();
    if (!child) _exit(counter_interrupt_check(fd,timer)?0:82);
    return wait_fixture(child,0);
}

static int timer_reader_rearm(int tfd,int old_armed) {
    struct itimerspec old={.it_value={.tv_sec=old_armed?3:0}},short_timer={.it_value={.tv_nsec=30000000}};
    if (timerfd_settime(tfd,0,&old,NULL)<0) return 0;
    struct counter_task reader={.fd=tfd,.started=0};
    pthread_t thread;
    if (pthread_create(&thread,NULL,counter_operation,&reader)) return 0;
    int ok=counter_started(&reader);
    usleep(20000);
    struct timespec before,after;
    int timed=clock_gettime(CLOCK_MONOTONIC,&before)==0;
    ok=timerfd_settime(tfd,0,&short_timer,NULL)==0 && ok;
    counter_join(thread,old_armed?"long-deadline timerfd rearm":"disarmed timerfd rearm");
    if (!timed || clock_gettime(CLOCK_MONOTONIC,&after)<0) return 0;
    long elapsed=(after.tv_sec-before.tv_sec)*1000+(after.tv_nsec-before.tv_nsec)/1000000;
    return ok && reader.result==8 && reader.value==1 && elapsed>=20 && elapsed<1500;
}

// The native millisecond conversion accepts this exact maximum *absolute*
// deadline. Never sleep until it: prove it is not spuriously ready, then
// rearm our own timer to a short real expiration while its reader waits.
static int timer_far_deadline_rearm(void) {
    int fd=timerfd_create(CLOCK_MONOTONIC,TFD_CLOEXEC|TFD_NONBLOCK);
    if (fd<0) return 0;
    struct itimerspec far={
        .it_value={.tv_sec=(time_t)(UINT64_MAX/1000),
                   .tv_nsec=(long)((UINT64_MAX%1000)*1000000UL)}
    };
    struct pollfd check_ready={fd,POLLIN,0};
    uint64_t canary=0x5731;
    int ok=timerfd_settime(fd,TFD_TIMER_ABSTIME,&far,NULL)==0 &&
           poll(&check_ready,1,0)==0 &&
           read(fd,&canary,8)==-1 && errno==EAGAIN && canary==0x5731 &&
           fcntl(fd,F_SETFL,0)==0 && !(fcntl(fd,F_GETFL)&O_NONBLOCK);
    if (ok) {
        struct counter_task reader={.fd=fd,.started=0,.finished=0};
        pthread_t thread;
        if (pthread_create(&thread,NULL,counter_operation,&reader)) ok=0;
        else {
            ok=counter_started(&reader);
            usleep(20000);
            ok=ok && !atomic_load_explicit(&reader.finished,memory_order_acquire);
            struct timespec before,after;
            int timed=clock_gettime(CLOCK_MONOTONIC,&before)==0;
            struct itimerspec short_timer={.it_value={.tv_nsec=30000000}};
            // Always attempt the short rearm even after an early-read
            // failure, so no worker depends on the original far deadline.
            int rearmed=timerfd_settime(fd,0,&short_timer,NULL)==0;
            counter_join(thread,"finite far-deadline timerfd rearm");
            timed=timed && clock_gettime(CLOCK_MONOTONIC,&after)==0;
            long elapsed=timed?(after.tv_sec-before.tv_sec)*1000+
                (after.tv_nsec-before.tv_nsec)/1000000:-1;
            ok=ok && rearmed && reader.result==8 && reader.value==1 &&
               elapsed>=20 && elapsed<1500;
        }
    }
    close(fd);
    return ok;
}

static void timer_counter_transactions(void) {
    int nonblock=timerfd_create(CLOCK_MONOTONIC,TFD_CLOEXEC|TFD_NONBLOCK);
    uint64_t value=0x5a31;
    int ok=nonblock>=0 && pair_flags(nonblock) && read(nonblock,&value,8)==-1 && errno==EAGAIN &&
           value==0x5a31 && read(nonblock,&value,7)==-1 && errno==EINVAL;
    check(ok,"timerfd disarmed nonblocking and short-size rejection");
    if (nonblock>=0) {
        struct itimerspec invalid={.it_value={.tv_nsec=1000000000}};
        ok=timerfd_settime(nonblock,0,&invalid,NULL)==-1 && errno==EINVAL;
        invalid.it_value.tv_nsec=0;invalid.it_value.tv_sec=-1;
        ok=ok && timerfd_settime(nonblock,0,&invalid,NULL)==-1 && errno==EINVAL;
        check(ok,"timerfd invalid timespec rejected before state change");
        struct itimerspec periodic={.it_value={.tv_nsec=20000000},.it_interval={.tv_nsec=20000000}};
        ok=timerfd_settime(nonblock,0,&periodic,NULL)==0;
        if (ok) usleep(75000);
        uint64_t out[2]={0,0x7319};
        ok=ok && counter_poll_ready(nonblock,500) &&
           read(nonblock,out,sizeof(out))==8 && out[0]>=2 && out[1]==0x7319;
        struct itimerspec disarmed={0};
        int clear=timerfd_settime(nonblock,0,&disarmed,NULL)==0 &&
                  read(nonblock,&value,8)==-1 && errno==EAGAIN;
        check(ok && clear,"timerfd actual periodic count, exact uint64 copy and disarm");
        close(nonblock);
    }

    int far_ok=timer_far_deadline_rearm();
    check(far_ok,"timerfd representable far absolute deadline remains unready and short rearm wakes bounded reader");
    if (far_ok) puts("linuxtest: native finite far-deadline timer remains unready and bounded actual rearm verified");

    int timer=timerfd_create(CLOCK_MONOTONIC,TFD_CLOEXEC);
    if (timer>=0) {
        check(timer_reader_rearm(timer,0),"blocking disarmed timerfd reader wakes after real settime");
        check(timer_reader_rearm(timer,1),"blocking long-deadline timerfd reader observes earlier real rearm");
        check(counter_interrupt_bounded(timer,1),"blocking timerfd read EINTR then real expiration recovery");
        close(timer);
    } else check(0,"blocking timerfd fixture");

    int event=eventfd(0,EFD_CLOEXEC);
    check(event>=0 && counter_interrupt_bounded(event,0),"blocking eventfd read EINTR then actual credit recovery");
    if (event>=0) close(event);
}

// Ordinary Linux poll waits on genuine owned timer File readiness. A
// device cap is not the caller's timeout; changes must recompute the cap
// against the original elapsed budget, including when polling an epollfd.
struct timer_poll_task {
    int fd,timeout,result,error,timed;
    short events,revents;
    long elapsed;
    atomic_uint started,finished;
};
static void *timer_poll_operation(void *arg) {
    struct timer_poll_task *t=arg;
    struct pollfd p={t->fd,t->events,0};
    struct timespec before,after;
    t->timed=clock_gettime(CLOCK_MONOTONIC,&before)==0;
    atomic_store_explicit(&t->started,1,memory_order_release);
    t->result=poll(&p,1,t->timeout);
    t->error=t->result<0?errno:0;t->revents=p.revents;
    t->timed=t->timed && clock_gettime(CLOCK_MONOTONIC,&after)==0;
    if (t->timed) t->elapsed=(after.tv_sec-before.tv_sec)*1000+
                            (after.tv_nsec-before.tv_nsec)/1000000;
    atomic_store_explicit(&t->finished,1,memory_order_release);
    return NULL;
}
static int timer_poll_started(struct timer_poll_task *t) {
    for (unsigned ms=0;ms<1000;ms+=10) {
        if (atomic_load_explicit(&t->started,memory_order_acquire)) return 1;
        usleep(10000);
    }
    return 0;
}
static struct itimerspec timer_after_ms(unsigned ms) {
    struct itimerspec spec={.it_value={.tv_sec=(time_t)(ms/1000),
                                     .tv_nsec=(long)(ms%1000)*1000000L}};
    return spec;
}
static int poll_after_actual_arm(int watched,int timer,int timeout) {
    struct itimerspec disarm={0};
    if (timerfd_settime(timer,0,&disarm,NULL)<0) return 0;
    struct timer_poll_task task={.fd=watched,.events=POLLIN,.timeout=timeout,.started=0,.finished=0};
    pthread_t thread;
    if (pthread_create(&thread,NULL,timer_poll_operation,&task)) return 0;
    int ok=timer_poll_started(&task);
    usleep(20000);
    ok=ok && !atomic_load_explicit(&task.finished,memory_order_acquire);
    struct itimerspec arm=timer_after_ms(30);
    int armed=timerfd_settime(timer,0,&arm,NULL)==0;
    counter_join(thread,"actual timer poll rearm"); // also bounds timeout=-1 fixture
    return ok && armed && task.result==1 && (task.revents&POLLIN) && task.timed &&
           task.elapsed>=20 && task.elapsed<1500;
}
// Ordinary sequential timeout, signal and readiness of one owned File.
// This uses normal wait lifetimes only; no deliberate signal/wake race or
// scheduler timing assumption is needed to pass.
static int ordinary_empty_poll_timeout(int fd) {
    struct timespec before,after;
    struct pollfd p={fd,POLLIN,0};
    if (clock_gettime(CLOCK_MONOTONIC,&before)<0) return 0;
    int n=poll(&p,1,40);
    if (clock_gettime(CLOCK_MONOTONIC,&after)<0) return 0;
    long elapsed=(after.tv_sec-before.tv_sec)*1000+(after.tv_nsec-before.tv_nsec)/1000000;
    return n==0 && !p.revents && elapsed>=35 && elapsed<1000;
}
static void *ordinary_wait_write(void *arg) {
    usleep(50000);
    return counter_operation(arg);
}
static void ordinary_poll_wait_lifetime(void) {
    int fd=eventfd(0,EFD_CLOEXEC|EFD_NONBLOCK);
    if (fd<0) { check(0,"ordinary wait own eventfd fixture");return; }
    check(ordinary_empty_poll_timeout(fd),"ordinary empty eventfd poll returns its finite timeout");

    struct sigaction sa={0},prior;
    sa.sa_handler=on_usr1;sigemptyset(&sa.sa_mask);
    if (sigaction(SIGUSR1,&sa,&prior)<0) {
        check(0,"ordinary poll signal fixture");close(fd);return;
    }
    got_signal=0;
    struct interrupter it={.fd=-1,.write_after=0};
    pthread_t worker;
    if (!pthread_create(&worker,NULL,interrupt_later,&it)) {
        struct pollfd p={fd,POLLIN,0};
        errno=0;int n=poll(&p,1,1000),error=errno;
        counter_join(worker,"ordinary poll interruption");
        check(n==-1 && error==EINTR && got_signal==SIGUSR1,
              "ordinary empty eventfd poll returns EINTR for its own signal");
    } else check(0,"start ordinary poll signal helper");
    check(sigaction(SIGUSR1,&prior,NULL)==0,"restore ordinary poll signal handler");
    check(ordinary_empty_poll_timeout(fd),"ordinary subsequent poll has no stale signal or readiness");

    struct counter_task writer={.fd=fd,.writing=1,.value=7};
    if (!pthread_create(&worker,NULL,ordinary_wait_write,&writer)) {
        int ready=counter_poll_read(fd,1000,7);
        counter_join(worker,"ordinary poll actual write");
        check(ready && writer.result==8 && ordinary_empty_poll_timeout(fd),
              "ordinary post-interrupt readiness consumes actual credit, then times out normally");
    } else check(0,"start ordinary poll credit helper");
    close(fd);
}
static void ordinary_timer_poll_transactions(void) {
    int timer=timerfd_create(CLOCK_MONOTONIC,TFD_NONBLOCK|TFD_CLOEXEC),ep=-1;
    if (timer<0) { check(0,"ordinary timer poll fixture");return; }
    int ok=poll_after_actual_arm(timer,timer,1000) && eventfd_value(timer,1);
    check(ok,"finite ordinary poll wakes on actual arm of previously disarmed timer");
    ok=poll_after_actual_arm(timer,timer,-1) && eventfd_value(timer,1);
    check(ok,"infinite ordinary poll wakes on actual arm of previously disarmed timer");

    // Old device cap is ~700ms; rearm to a timer well beyond the caller's
    // original 1000ms budget. Returning at the obsolete cap or restarting
    // the budget after the ~350ms rearm are both failures.
    struct itimerspec first=timer_after_ms(700),later=timer_after_ms(3000),disarm={0};
    ok=timerfd_settime(timer,0,&first,NULL)==0;
    if (ok) {
        struct timer_poll_task task={.fd=timer,.events=POLLIN,.timeout=1000,.started=0,.finished=0};
        pthread_t thread;
        if (pthread_create(&thread,NULL,timer_poll_operation,&task)) ok=0;
        else {
            ok=timer_poll_started(&task);
            usleep(350000);
            struct pollfd p={timer,POLLIN,0};
            ok=ok && !atomic_load_explicit(&task.finished,memory_order_acquire) && poll(&p,1,0)==0;
            int rearmed=timerfd_settime(timer,0,&later,NULL)==0;
            counter_join(thread,"ordinary poll with extended cap");
            ok=ok && rearmed && task.result==0 && task.revents==0 && task.timed &&
                task.elapsed>=850 && task.elapsed<1250;
            if (!ok) printf("  timer poll overall budget: result %d errno %d elapsed %ldms\n",
                            task.result,task.error,task.elapsed);
        }
    }
    int reset=timerfd_settime(timer,0,&disarm,NULL)==0;
    uint64_t value=0;
    check(ok && reset && read(timer,&value,8)==-1 && errno==EAGAIN,
          "ordinary poll rearm beyond caller budget preserves original timeout without obsolete cap");

    // Deliberately keep a genuine elapsed timer unread. Poll requests
    // which do not ask for read readiness must still wait their own
    // requested duration, not expire immediately from the timer's cap.
    struct itimerspec expired=timer_after_ms(30);
    ok=timerfd_settime(timer,0,&expired,NULL)==0 && counter_poll_ready(timer,1000);
    if (ok) {
        const short masks[]={0,POLLOUT,POLLPRI};
        for (unsigned i=0;i<sizeof(masks)/sizeof(masks[0]);++i) {
            struct pollfd p={timer,masks[i],0};
            struct timespec before,after;
            int timed=clock_gettime(CLOCK_MONOTONIC,&before)==0;
            int n=poll(&p,1,60);
            timed=timed && clock_gettime(CLOCK_MONOTONIC,&after)==0;
            long elapsed=timed?(after.tv_sec-before.tv_sec)*1000+
                               (after.tv_nsec-before.tv_nsec)/1000000:-1;
            if (n!=0 || p.revents || elapsed<45 || elapsed>=1000) ok=0;
        }
        ok=counter_poll_read(timer,0,1) && ok;
    }
    check(ok,"unrequested timer readiness does not shorten poll; genuine unread expiration is retained");

    ep=epoll_create1(EPOLL_CLOEXEC);
    if (ep>=0) {
        struct epoll_event in={.events=EPOLLIN,.data.u64=91},out={0};
        ok=epoll_ctl(ep,EPOLL_CTL_ADD,timer,&in)==0 && poll_after_actual_arm(ep,timer,1000) &&
           epoll_wait(ep,&out,1,0)==1 && (out.events&EPOLLIN) && out.data.u64==91 &&
           eventfd_value(timer,1);
        check(ok,"ordinary poll of actual epoll File recomputes registered timer cap after rearm");
    } else check(0,"ordinary poll(epollfd) timer fixture");
    if (ep>=0) close(ep);
    close(timer);
}

static void processes(void) {
    int global = 5;
    pid_t pid = fork();
    if (pid == 0) {
        global = 99;  // the parent must not see this
        _exit(7);
    }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7 && global == 5,
          "fork: the child's exit code, memory not shared");

    int p[2];
    pipe(p);
    pid = fork();
    if (pid == 0) {
        close(p[0]);
        write(p[1], "from child", 10);
        _exit(0);
    }
    close(p[1]);
    char buf[16] = {0};
    check(read(p[0], buf, 10) == 10 && strcmp(buf, "from child") == 0, "fork: a pipe between parent and child");
    close(p[0]);
    waitpid(pid, &status, 0);

    pid = fork();
    if (pid == 0) {
        char* args[] = {"/bin/linuxtest", "exit-with", "42", NULL};
        execve("/bin/linuxtest", args, environ);
        _exit(1);
    }
    check(waitpid(pid, &status, 0) == pid && WEXITSTATUS(status) == 42, "execve: a new program in the child, argv");

    char* args[] = {"linuxtest", "exit-with", "3", NULL};
    check(posix_spawn(&pid, "/bin/linuxtest", NULL, NULL, args, environ) == 0 && waitpid(pid, &status, 0) == pid &&
              WEXITSTATUS(status) == 3,
          "posix_spawn + waitpid");
    check(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD, "waitpid with no children left: ECHILD");

    if (access("/bin/dyntest", F_OK) == 0) {  // built with the dynamic musl (make ports)
        char* dargs[] = {"dyntest", NULL};
        check(posix_spawn(&pid, "/bin/dyntest", NULL, NULL, dargs, environ) == 0 && waitpid(pid, &status, 0) == pid &&
                  WIFEXITED(status) && WEXITSTATUS(status) == 0,
              "dynamic linking: ld-musl, a DT_NEEDED library with TLS, dlopen + dlsym");
    }
}

static void network(void) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int e = getaddrinfo("example.com", "80", &hints, &res);
    check(e == 0 && res, "getaddrinfo(example.com): DNS over UDP");
    if (e) {
        printf("        %s\n", gai_strerror(e));
        return;
    }
    int s = socket(AF_INET, SOCK_STREAM, 0);
    check(s >= 0 && connect(s, res->ai_addr, res->ai_addrlen) == 0, "TCP connect");
    const char* req = "GET / HTTP/1.0\r\nHost: example.com\r\n\r\n";
    check(send(s, req, strlen(req), 0) == (ssize_t)strlen(req), "send");
    char buf[512] = {0};
    struct pollfd pf = {s, POLLIN, 0};
    check(poll(&pf, 1, 5000) == 1, "poll: the answer arrives");
    ssize_t n = recv(s, buf, sizeof buf - 1, 0);
    check(n > 12 && strncmp(buf, "HTTP/1.", 7) == 0, "recv: an HTTP response");
    close(s);
    freeaddrinfo(res);
}

int main(int argc, char** argv) {
    if (argc == 3 && strcmp(argv[1], "exit-with") == 0) return atoi(argv[2]);
    int net = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "net") == 0) net = 1;
        if (strcmp(argv[i], "-q") == 0) quiet = 1;
    }
    if (!quiet) printf("linuxtest: %s\n", argv[0]);
    files();
    large_readonly_mapping();
    memory();
    threads();
    concurrent_private_memory();
    pipes_and_time();
    processes();
    signals();
    unix_sockets();
    int ordinary_before=failed;
    pair_output_transactions();
    owned_scm_transactions();
    owned_accept_transaction();
    if (failed==ordinary_before) puts("linuxtest: ordinary pair/SCM/accept output rollback and actual successful transfer verified");
    event_objects();
    int epoll_before=failed;
    epoll_file_identity();
    epoll_live_wait();
    if (failed==epoll_before) puts("linuxtest: native epoll own File identity, weak last-close, fork, oneshot and real wait notifications verified");
    int counter_before=failed;
    event_counter_transactions();
    timer_counter_transactions();
    if (failed==counter_before) puts("linuxtest: actual eventfd/timerfd atomic credits, bounded waits, rearm and interrupt recovery verified");
    int timer_poll_before=failed;
    ordinary_timer_poll_transactions();
    if (failed==timer_poll_before) puts("linuxtest: ordinary poll actual timer rearm, retained overall deadline, unrequested readiness and epollfd verified");
    int wait_lifetime_before=failed;
    ordinary_poll_wait_lifetime();
    if (failed==wait_lifetime_before) puts("linuxtest: ordinary finite poll timeout, own signal and actual readiness lifetime verified");
    shared_map_rejections();
    shared_map_inheritance();
    shared_map_exit();
    concurrent_shared_maps();
    if (net) network();
    if (!quiet || failed) printf("linuxtest: %d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
