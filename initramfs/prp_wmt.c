// Start the radio of MediaTek phones that use the WMT driver (wmt_drv.ko).
//
//   prp-wmt serve <firmware folder> <ready file>
//       Start the driver, then stay and answer its requests for firmware. Creates the
//       ready file when the Wi-Fi modules can be loaded.
//   prp-wmt calibration <file>   hand the phone's Wi-Fi calibration to the driver
//   prp-wmt on | off             switch Wi-Fi on or off
//
// On Android this is the work of wmt_loader, wmt_launcher and wlan_assistant. The
// requests and their order follow those programs and the driver's source.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// /dev/wmtdetect, common_detect/wmt_detect.h
#define DETECT_SET_CHIP      _IOW('w', 1, int)
#define DETECT_GET_SOC_CHIP  _IOR('w', 3, int)
#define DETECT_MODULE_INIT   _IOR('w', 4, int)
#define DETECT_CLEANUP       _IOR('w', 5, int)
#define DETECT_GET_RADIO     _IOR('w', 9, int)
#define DETECT_HW_INIT       _IOR('w', 10, int)

// /dev/stpwmt, common_main/linux/wmt_dev.c
#define WMT_SET_MODE         _IOW(0xa0, 5, int)
#define WMT_SET_KILLED       _IOW(0xa0, 13, int)
#define WMT_SET_ROM_PATCH    _IOW(0xa0, 31, char *)
#define MODE_BTIF_FM_COMM    0x23  // STP_BTIF_FULL, WMT_FM_COMM << 4

#define WIFI_SWITCH "/dev/wmtWifi"
#define MAX_CALIBRATION 4096

struct rom_patch {  // struct wmt_rom_patch_info
    uint32_t type;
    uint8_t address[4];
    char name[256];
};

static void say(const char *what, int value) {
    printf("prp-wmt: %s (0x%x)\n", what, (unsigned)value);
    fflush(stdout);
}

static int fail(const char *what) {
    fprintf(stderr, "prp-wmt: %s: %s\n", what, strerror(errno));
    return 1;
}

static int open_device(const char *path) {
    for(int i = 0; i < 50; i++) {  // the node can appear a moment after the driver
        const int fd = open(path, O_RDWR | O_CLOEXEC);
        if(fd >= 0 || (errno != ENOENT && errno != ENXIO)) return fd;
        usleep(100000);
    }
    return -1;
}

// The radio chip decides which firmware fits: the names end in _1d_1 or _1e_1.
static char variant(int detect) {
    const int radio = ioctl(detect, DETECT_GET_RADIO, 0);
    say("radio chip", radio);
    return radio == 0x6631 ? 'd' : radio == 0x6635 ? 'e' : 0;
}

// Tell the driver where each firmware part goes in memory. Every *_hdr.bin starts with
// 16 bytes date, 4 platform, 2 hardware and 2 software version, 4 address and 4 type.
static int send_patches(int wmt, const char *folder, char kind) {
    char ending[] = "_1?_1_hdr.bin";
    ending[2] = kind;
    DIR *dir = opendir(folder);
    if(!dir) return fail(folder);
    int sent = 0;
    for(struct dirent *e; (e = readdir(dir));) {
        const size_t len = strlen(e->d_name), tail = strlen(ending);
        if(len <= tail || strncmp(e->d_name, "soc", 3) != 0 ||
           strcmp(e->d_name + len - tail, ending) != 0) continue;
        char path[512];
        snprintf(path, sizeof(path), "%s/%s", folder, e->d_name);
        uint8_t head[32];
        const int fd = open(path, O_RDONLY | O_CLOEXEC);
        const int ok = fd >= 0 && read(fd, head, sizeof(head)) == (ssize_t)sizeof(head);
        if(fd >= 0) close(fd);
        // A wrong address would overwrite other memory, so be strict about the header.
        if(!ok || memcmp(head + 16, "ALPS", 4) != 0 || head[28] || head[29] || head[30]) {
            fprintf(stderr, "prp-wmt: %s is not a firmware part\n", e->d_name);
            continue;
        }
        struct rom_patch p = {.type = head[31]};
        memcpy(p.address, head + 24, 4);
        p.address[0] = 0;  // holds the part's number, not an address
        snprintf(p.name, sizeof(p.name), "%s", e->d_name);
        if(ioctl(wmt, WMT_SET_ROM_PATCH, &p) != 0) {
            fail(e->d_name);
            continue;
        }
        printf("prp-wmt: %s, type %u, address %02x%02x00\n", p.name, p.type,
               p.address[2], p.address[1]);
        sent++;
    }
    closedir(dir);
    fflush(stdout);
    return sent > 0 ? 0 : 1;
}

static int serve(const char *folder, const char *ready) {
    const int detect = open_device("/dev/wmtdetect");
    if(detect < 0) return fail("/dev/wmtdetect");
    if(ioctl(detect, DETECT_HW_INIT, 0) != 0) return fail("starting the radio hardware");
    const int chip = ioctl(detect, DETECT_GET_SOC_CHIP, 0);
    say("chip", chip);
    if(chip <= 0) return 1;
    ioctl(detect, DETECT_SET_CHIP, chip);
    if(ioctl(detect, DETECT_CLEANUP, chip) != 0) return fail("preparing the driver");
    if(ioctl(detect, DETECT_MODULE_INIT, chip) != 0) return fail("starting the driver");
    char kind = variant(detect);

    const int wmt = open_device("/dev/stpwmt");
    if(wmt < 0) return fail("/dev/stpwmt");
    if(ioctl(wmt, WMT_SET_MODE, MODE_BTIF_FM_COMM) != 0) return fail("setting the mode");
    ioctl(wmt, WMT_SET_KILLED, 0);

    const int flag = open(ready, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if(flag < 0) return fail(ready);
    close(flag);
    say("ready", chip);

    for(;;) {
        struct pollfd p = {.fd = wmt, .events = POLLIN};
        if(poll(&p, 1, -1) < 0) {
            if(errno == EINTR) continue;
            return fail("waiting for the driver");
        }
        char request[256] = {0};
        const ssize_t n = read(wmt, request, sizeof(request) - 1);
        if(n <= 0) { usleep(20000); continue; }
        printf("prp-wmt: driver asks: %s\n", request);
        fflush(stdout);
        int bad = 0;
        if(strcmp(request, "srh_rom_patch") == 0) {
            if(!kind) kind = variant(detect);
            bad = !kind || send_patches(wmt, folder, kind);
        }
        // Everything else needs no work here, but the driver waits for an answer.
        const char *answer = bad ? "fail" : "ok";
        if(write(wmt, answer, strlen(answer)) < 0) fail("answering");
    }
}

static int send_switch(const void *data, size_t len, const char *what) {
    const int fd = open_device(WIFI_SWITCH);
    if(fd < 0) return fail(WIFI_SWITCH);
    const ssize_t n = write(fd, data, len);
    const int r = n == (ssize_t)len ? 0 : (n >= 0 ? (errno = EIO) : 0, fail(what));
    close(fd);
    return r;
}

static int calibration(const char *path) {
    static char buf[12 + MAX_CALIBRATION + 1] = "WR-BUF:NVRAM";
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if(fd < 0) return fail(path);
    const ssize_t n = read(fd, buf + 12, MAX_CALIBRATION + 1);
    close(fd);
    if(n < 512 || n > MAX_CALIBRATION) {
        fprintf(stderr, "prp-wmt: %s has an unexpected size\n", path);
        return 1;
    }
    return send_switch(buf, 12 + (size_t)n, "sending the calibration");
}

int main(int argc, char **argv) {
    if(argc == 4 && strcmp(argv[1], "serve") == 0) return serve(argv[2], argv[3]);
    if(argc == 3 && strcmp(argv[1], "calibration") == 0) return calibration(argv[2]);
    if(argc == 2 && strcmp(argv[1], "on") == 0) return send_switch("1", 1, "switching Wi-Fi on");
    if(argc == 2 && strcmp(argv[1], "off") == 0) return send_switch("0", 1, "switching Wi-Fi off");
    fprintf(stderr, "usage: prp-wmt serve <firmware> <ready file> | calibration <file> | on | off\n");
    return 2;
}
