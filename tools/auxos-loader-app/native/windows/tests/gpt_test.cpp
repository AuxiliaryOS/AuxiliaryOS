// SPDX-License-Identifier: GPL-3.0-or-later
// gpt_test IMAGE SECTOR: changes the table of an image with three partitions; gpt.sh makes them and has sfdisk look.
#include "gpt.h"
#include <cassert>
#include <cstdio>
#include <fcntl.h>
#include <unistd.h>
#include <stdexcept>
#include <sys/stat.h>
using droidvm::Gpt;
template <class F> void refused(F f, const char* what) { try { f(); } catch (const std::exception& e) { printf("  refused (%s): %s\n", what, e.what()); return; } printf("NOT REFUSED %s\n", what); _exit(1); }
int main(int, char** v) {
    const uint32_t sector = uint32_t(atoi(v[2])); const uint64_t M = 1 << 20;
    int fd = open(v[1], O_RDWR); struct stat st; fstat(fd, &st);
    { Gpt t(fd, sector, st.st_size);
      for (auto& p : t.partitions()) printf("  %d %llu+%llu %s\n", p.number, (unsigned long long)p.start / M, (unsigned long long)p.size / M, p.name.c_str());
      t.rename(3, "\xe7\xb3\xbb \xe7\x9b\x98"); t.resize(2, 100 * M); // a name that is not ASCII
      refused([&] { t.resize(2, 5000 * M); }, "over the next"); refused([&] { t.add(10 * M, M, Gpt::basic_data, "x"); }, "on another");
      refused([&] { t.rename(3, std::string(36, 'a')); }, "long name"); refused([&] { t.resize(2, 100); }, "no sector"); refused([&] { t.remove(9); }, "none");
      const auto end = t.at(2).start + t.at(2).size; printf("  room %llu MiB\n", (unsigned long long)t.room_at(end) / M);
      const int n = t.add(end, t.room_at(end), Gpt::linux_data, "new"); printf("  added %d\n", n); t.remove(1); t.write(fd); }
    { Gpt t(fd, sector, st.st_size); assert(t.at(3).name == "\xe7\xb3\xbb \xe7\x9b\x98" && t.at(2).size == 100 * M); refused([&] { t.at(1); }, "removed"); }
    // damage to either copy
    for (off_t at : {off_t(sector) + 60, st.st_size - off_t(sector) + 60, off_t(2 * sector) + 200}) { char c; pread(fd, &c, 1, at); char d = c ^ 1; pwrite(fd, &d, 1, at);
      refused([&] { Gpt t(fd, sector, st.st_size); }, "damaged"); pwrite(fd, &c, 1, at); }
    Gpt t(fd, sector, st.st_size); puts("ok");
}
