// Linux ABI client. Keep this definition independent of the driver's bridge.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct version { unsigned cmd, reply; char string[64]; };
#define CHECK_VERSION _IOWR('F', 210, struct version)
#define CHECK(expr) do { if (!(expr)) { printf("nvtest line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; } } while (0)

int main(void) {
    int fd = open("/dev/nvidiactl", O_RDWR);
    CHECK(fd >= 0);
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
    CHECK(ioctl(fd, _IOWR('F', 210, int), &v) == -1);
    CHECK(ioctl(fd, _IOWR('F', 200, struct version), &v) == -1);
    CHECK(close(fd) == 0);
    fd = open("/dev/drivers/nvidia", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(ioctl(fd, 0xd021, 0) == EXPECT_FW_MASK);
    for (int i = 0; i < 16; ++i) {
        CHECK(ioctl(fd, 0xd022, 0) == 1);
        CHECK(ioctl(fd, 0xd023, 0) == 1);
    }
    CHECK(close(fd) == 0);
    puts("nvtest: version negotiation, NVPort, CPU and DMA mappings passed");
    return 0;
}
