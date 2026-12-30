// Restart with an argument for the platform's restart handler, for example
// "download" on Samsung devices. BusyBox reboot cannot pass one.

#include <linux/reboot.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if(argc != 2) {
        fprintf(stderr, "usage: %s <reason>\n", argv[0]);
        return 2;
    }
    sync();
    syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
            LINUX_REBOOT_CMD_RESTART2, argv[1]);
    perror("reboot");
    return 1;
}
