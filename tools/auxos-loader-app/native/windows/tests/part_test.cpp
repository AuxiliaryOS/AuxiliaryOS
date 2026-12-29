// SPDX-License-Identifier: GPL-3.0-or-later
// For partitions.sh, on Android as root: a disk of an image file, and the operations of the app on it.
#include "host/partition_edit.h"
#include "host/partition_image.h"
#include "common/wire.h"
#include "host/gpt.h"
#include <linux/blkpg.h>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/loop.h>
#include <sys/ioctl.h>
#include <unistd.h>
int main(int c, char** v) {
    if (!strcmp(v[1], "loop")) {
        const int control = open("/dev/loop-control", O_RDWR), n = ioctl(control, LOOP_CTL_GET_FREE);
        char path[64]; snprintf(path, 64, "/dev/block/loop%d", n);
        int dev = -1; for (int i = 0; i < 50 && (dev = open(path, O_RDWR)) < 0; ++i) usleep(50000);
        loop_config config{}; config.fd = open(v[2], O_RDWR); config.block_size = 4096; config.info.lo_flags = LO_FLAGS_PARTSCAN;
        if (ioctl(dev, LOOP_CONFIGURE, &config)) return perror("loop"), 1;
        // the kernel's own scan of loop devices may be off
        droidvm::Gpt table(dev, 4096, uint64_t(lseek(dev, 0, SEEK_END)));
        for (const auto& p : table.partitions()) {
            blkpg_partition part{}; part.start = int64_t(p.start), part.length = int64_t(p.size), part.pno = p.number;
            blkpg_ioctl_arg arg{}; arg.op = BLKPG_ADD_PARTITION, arg.datalen = sizeof(part), arg.data = &part;
            if (ioctl(dev, BLKPG, &arg)) perror("partition");
        }
        puts(path); return 0;
    }
    if (!strcmp(v[1], "copy")) try { // copy JSON FILE FLAGS
        const auto op = droidvm::wire::parse(v[2]);
        droidvm::Fd file(open(v[3], op["action"] == "partition-backup" ? O_RDWR | O_CREAT | O_TRUNC : O_RDONLY, 0600));
        int calls = 0;
        printf("  ok %s", droidvm::wire::stringify(droidvm::copy_partition(op, file, [&](const char*, uint64_t, uint64_t) { return ++calls, true; })).c_str());
        printf(" %d calls, file %lld\n", calls, (long long)lseek(file.get(), 0, SEEK_END)); return 0;
    } catch (const droidvm::PartitionError& e) { printf("  %s: %s %s\n", e.code.c_str(), e.what(), droidvm::wire::stringify(e.details).c_str()); return 1;
    } catch (const std::exception& e) { printf("  EXCEPTION %s\n", e.what()); return 1; }
    droidvm::PartitionPlaces places{v[1], v[2], v[3]}; int bad = 0;
    for (int i = 4; i < c; ++i) try {
        printf("  ok %s\n", droidvm::wire::stringify(droidvm::edit_partition(droidvm::wire::parse(v[i]), places)).c_str());
    } catch (const droidvm::PartitionError& e) { printf("  %s: %s %s\n", e.code.c_str(), e.what(), droidvm::wire::stringify(e.details).c_str()); bad = 1;
    } catch (const std::exception& e) { printf("  EXCEPTION %s\n", e.what()); bad = 1; }
    return bad;
}
