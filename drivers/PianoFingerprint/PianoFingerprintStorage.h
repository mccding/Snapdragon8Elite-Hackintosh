// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <sys/vnode.h>
#include "PianoFingerprintListeners.h"

namespace pianofp {

// Serialized by the service's QTEE lock. Open vnodes keep a usecount and
// reacquire an iocount for each operation so idle descriptors permit reclaim.
class Storage {
public:
    int bind(const char *path);
    void clear();
    int open(const listener::Path &, uint32_t flags, uint32_t &fd);
    int read(uint32_t fd, uint8_t *, uint32_t count, uint32_t &done);
    int write(uint32_t fd, const uint8_t *, uint32_t count, uint32_t &done);
    int close(uint32_t fd);
    int seek(uint32_t fd, int32_t offset, uint32_t whence, uint32_t &position);
    int remove(const listener::Path &);
    int rename(const listener::Path &, const listener::Path &);
    int stat(uint32_t fd, listener::Stat &);
    int flush(uint32_t fd);
    int readPath(const listener::Path &, int32_t offset, uint8_t *, uint32_t count, uint32_t &done);
    int writePath(const listener::Path &, int32_t offset, const uint8_t *, uint32_t count, bool backup, uint32_t &done);

private:
    struct File { vnode_t vnode; uint32_t vid; int flags; uint64_t position; };
    vnode_t root_ = nullptr;
    uint32_t rootVid_ = 0, tempCounter_ = 0;
    File files_[listener::kMaxFds] = {};

    File *file(uint32_t fd);
    int parent(const listener::Path &, vnode_t &dir, const char *&leaf);
    int openFile(const listener::Path &, int flags, vnode_t &);
    int tempFile(const listener::Path &, listener::Path &temp, vnode_t &);
    int backupFile(const listener::Path &);
};

} // namespace pianofp
