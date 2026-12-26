// SPDX-License-Identifier: BSD-2-Clause-Patent
#define BSD_KERNEL_PRIVATE 1 // nameidata for vnode-relative open/remove/rename
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-volatile"
#include "PianoFingerprintStorage.h"

#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
extern "C" {
#include <sys/namei.h>
}
#include <sys/stat.h>
#include <sys/vnode_if.h>
#pragma clang diagnostic pop

// Matching the BSD private vnode ABI without bringing in filedesc internals.
extern "C" int vn_open(struct nameidata *, int fmode, int cmode);

namespace pianofp {
namespace {

using listener::Path;

int wireError(int error) {
    switch (error) {
        case 0: return 0;
        case ENOENT: return 2;
        case EBADF: return 9;
        case ENOMEM: return 12;
        case EPERM: case EACCES: case ELOOP: case EROFS: case ENOTCAPABLE: return 13;
        case EEXIST: return 17;
        case ENOTDIR: return 20;
        case EISDIR: return 21;
        case EINVAL: case EFBIG: case EOVERFLOW: return 22;
        case EMFILE: return 24;
        case ENOSPC: case EDQUOT: return 28;
        case ENAMETOOLONG: return 36;
        case ENOSYS: case ENOTSUP: return 38;
        default: return 5;
    }
}

vfs_context_t context() { return vfs_context_kernel(); }

int checkVnode(vnode_t vp, bool directory, bool privateDir = false) {
    if (directory && !vnode_isdir(vp)) return ENOTDIR;
    if (!directory && !vnode_isreg(vp)) return vnode_isdir(vp) ? EISDIR : EACCES;
    vnode_attr va = {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_acl);
    if (!directory) VATTR_WANTED(&va, va_nlink);
    const int error = vnode_getattr(vp, &va, context());
    const bool hasAcl = va.va_acl != nullptr;
    if (hasAcl) kauth_acl_free(va.va_acl);
    if (error) return error;
    if (!VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode) ||
        hasAcl || va.va_uid != 0 || (va.va_mode & (privateDir ? 0077 : 0022))) return EACCES;
    if (!directory && (!VATTR_IS_SUPPORTED(&va, va_nlink) || va.va_nlink != 1)) return EACCES;
    return 0;
}

void leafLookup(nameidata &nd, uint32_t operation, path_operation intent, uint32_t flags, const char *leaf, vnode_t dir) {
    NDINIT(&nd, operation, intent, USEDVP | NOCROSSMOUNT | CN_FIRMLINK_NOFOLLOW | flags,
           UIO_SYSSPACE, reinterpret_cast<user_addr_t>(leaf), context());
    nd.ni_dvp = dir;
    nd.ni_flag |= NAMEI_NOFOLLOW_ANY | NAMEI_RESOLVE_BENEATH | NAMEI_NODOTDOT;
}

int lookupLeaf(vnode_t dir, const char *leaf, vnode_t &vp) {
    nameidata nd = {};
    leafLookup(nd, LOOKUP, OP_LOOKUP, 0, leaf, dir);
    const int error = namei(&nd);
    if (!error) {
        vp = nd.ni_vp;
        nameidone(&nd);
    }
    return error;
}

int walk(vnode_t &dir, const char *path, const char *end, bool privateLeaf = false) {
    while (path != end) {
        char component[PIANO_FP_PATH_BYTES];
        const char *split = path;
        while (split != end && *split != '/') ++split;
        const size_t length = size_t(split - path);
        memcpy(component, path, length);
        component[length] = 0;

        vnode_t next = nullptr;
        int error = lookupLeaf(dir, component, next);
        if (!error && vnode_mount(dir) != vnode_mount(next)) error = EXDEV;
        if (!error) error = checkVnode(next, true, privateLeaf && split == end);
        if (error) {
            if (next) vnode_put(next);
            return error;
        }
        vnode_put(dir);
        dir = next;
        path = split == end ? end : split + 1;
    }
    return 0;
}

int fileSize(vnode_t vp, uint64_t &size) {
    vnode_attr va = {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    const int error = vnode_getattr(vp, &va, context());
    if (error) return error;
    if (!VATTR_IS_SUPPORTED(&va, va_data_size)) return EIO;
    size = va.va_data_size;
    return 0;
}

int transfer(vnode_t vp, enum uio_rw direction, void *data, uint32_t count, uint64_t offset, uint32_t &done) {
    done = 0;
    if (!count) return 0;
    if (offset > INT64_MAX - uint64_t(count)) return EFBIG;
    int residual = 0;
    const int error = vn_rdwr(direction, vp, static_cast<char *>(data), int(count), off_t(offset),
                              UIO_SYSSPACE, direction == UIO_WRITE ? IO_UNIT : 0,
                              vfs_context_ucred(context()), &residual, nullptr);
    if (error) return error;
    if (residual < 0 || uint32_t(residual) > count) return EIO;
    done = count - uint32_t(residual);
    return 0;
}

int flushVnode(vnode_t vp) { return VNOP_FSYNC(vp, MNT_WAIT, context()); }

void finishLookup(nameidata &nd) {
    nameidone(&nd);
    if (nd.ni_vp) vnode_put(nd.ni_vp);
    if (nd.ni_dvp) vnode_put(nd.ni_dvp);
}

} // namespace

int Storage::bind(const char *path) {
    if (root_) return 0;
    vnode_t dir = nullptr;
    // /private/var can be a system-managed firmlink to Data. Below the
    // piano directory, every component is resolved from a checked vnode.
    int error = vnode_lookup("/private/var/piano", VNODE_LOOKUP_NOFOLLOW_ANY | VNODE_LOOKUP_NOFOLLOW,
                             &dir, context());
    if (error) return wireError(error);
    error = checkVnode(dir, true);
    constexpr size_t start = sizeof("/private/var/piano/") - 1;
    if (!error) error = walk(dir, path + start, path + strlen(path), true);
    if (!error) error = vnode_ref(dir);
    if (!error) {
        root_ = dir;
        rootVid_ = vnode_vid(dir);
    }
    vnode_put(dir);
    return wireError(error);
}

void Storage::clear() {
    for (uint32_t fd = 1; fd <= listener::kMaxFds; ++fd)
        if (file(fd)) close(fd);
    if (root_) vnode_rele(root_);
    root_ = nullptr;
    rootVid_ = 0;
}

Storage::File *Storage::file(uint32_t fd) {
    return fd && fd <= listener::kMaxFds && files_[fd - 1].vnode ? &files_[fd - 1] : nullptr;
}

int Storage::parent(const Path &path, vnode_t &dir, const char *&leaf) {
    if (!root_ || vnode_getwithvid(root_, rootVid_)) return ENOENT;
    dir = root_;
    const char *last = strrchr(path.bytes, '/');
    leaf = last ? last + 1 : path.bytes;
    const int error = last ? walk(dir, path.bytes, last) : 0;
    if (error) {
        vnode_put(dir);
        dir = nullptr;
    }
    return error;
}

int Storage::openFile(const Path &path, int flags, vnode_t &vp) {
    vp = nullptr;
    vnode_t dir = nullptr;
    const char *leaf;
    int error = parent(path, dir, leaf);
    if (error) return error;
    vnode_t found = nullptr;
    error = lookupLeaf(dir, leaf, found);
    if (!error) {
        error = vnode_mount(found) == vnode_mount(dir) ? checkVnode(found, false) : EXDEV;
        vnode_put(found);
    } else if (error == ENOENT && (flags & O_CREAT)) {
        error = 0;
    }
    if (!error) {
        nameidata nd = {};
        // Delay truncation until the returned vnode is verified.
        const int openFlags = (flags & ~O_TRUNC) | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH | O_UNIQUE;
        leafLookup(nd, LOOKUP, OP_OPEN, 0, leaf, dir);
        error = vn_open(&nd, openFlags, 0600);
        if (!error) {
            vp = nd.ni_vp;
            error = vnode_mount(vp) == vnode_mount(dir) ? checkVnode(vp, false) : EXDEV;
            if (!error && (flags & O_TRUNC)) {
                vnode_attr va = {};
                VATTR_INIT(&va);
                VATTR_SET(&va, va_data_size, 0);
                error = vnode_setattr(vp, &va, context());
            }
            if (error) {
                vnode_close(vp, flags & FMASK, context());
                vp = nullptr;
            }
        }
    }
    vnode_put(dir);
    return error;
}

int Storage::open(const Path &path, uint32_t wireFlags, uint32_t &fd) {
    uint32_t slot = 0;
    while (slot < listener::kMaxFds && files_[slot].vnode) ++slot;
    if (slot == listener::kMaxFds) return wireError(EMFILE);
    const uint32_t access = wireFlags & listener::kAccessMask;
    int flags = access == 0 ? FREAD : access == 1 ? FWRITE : FREAD | FWRITE;
    if (wireFlags & listener::kCreate) flags |= O_CREAT;
    if (wireFlags & listener::kExclusive) flags |= O_EXCL;
    if (wireFlags & listener::kTruncate) flags |= O_TRUNC;
    if (wireFlags & listener::kAppend) flags |= FAPPEND;
    if (wireFlags & listener::kSync) flags |= FFSYNC;
    vnode_t vp;
    const int error = openFile(path, flags, vp);
    if (error) return wireError(error);
    files_[slot] = {vp, vnode_vid(vp), flags & FMASK, 0};
    vnode_put(vp);
    fd = slot + 1;
    return 0;
}

int Storage::close(uint32_t fd) {
    auto *f = file(fd);
    if (!f) return wireError(EBADF);
    const File old = *f;
    *f = {};
    const int error = vnode_getwithref(old.vnode);
    if (!error) return wireError(vnode_close(old.vnode, old.flags, context()));
    vnode_rele_ext(old.vnode, old.flags, 0);
    return wireError(error);
}

int Storage::read(uint32_t fd, uint8_t *to, uint32_t count, uint32_t &done) {
    auto *f = file(fd);
    if (!f || !(f->flags & FREAD) || vnode_getwithvid(f->vnode, f->vid)) return wireError(EBADF);
    const int error = transfer(f->vnode, UIO_READ, to, count, f->position, done);
    if (!error) f->position += done;
    vnode_put(f->vnode);
    return wireError(error);
}

int Storage::write(uint32_t fd, const uint8_t *from, uint32_t count, uint32_t &done) {
    auto *f = file(fd);
    if (!f || !(f->flags & FWRITE) || vnode_getwithvid(f->vnode, f->vid)) return wireError(EBADF);
    uint64_t offset = f->position;
    int error = f->flags & FAPPEND ? fileSize(f->vnode, offset) : 0;
    if (!error) error = transfer(f->vnode, UIO_WRITE, const_cast<uint8_t *>(from), count, offset, done);
    if (!error) {
        f->position = offset + done;
        if (f->flags & FFSYNC) error = flushVnode(f->vnode);
    }
    vnode_put(f->vnode);
    return wireError(error);
}

int Storage::seek(uint32_t fd, int32_t offset, uint32_t whence, uint32_t &position) {
    auto *f = file(fd);
    if (!f) return wireError(EBADF);
    uint64_t base = whence == 1 ? f->position : 0;
    if (whence == 2) {
        if (vnode_getwithvid(f->vnode, f->vid)) return wireError(EBADF);
        const int error = fileSize(f->vnode, base);
        vnode_put(f->vnode);
        if (error) return wireError(error);
    }
    if (base > UINT32_MAX) return wireError(EINVAL);
    const int64_t next = int64_t(base) + offset;
    if (next < 0 || next > INT32_MAX) return wireError(EINVAL);
    position = uint32_t(next);
    f->position = position;
    return 0;
}

int Storage::stat(uint32_t fd, listener::Stat &out) {
    auto *f = file(fd);
    if (!f || vnode_getwithvid(f->vnode, f->vid)) return wireError(EBADF);
    vnode_attr va = {};
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_fileid);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_total_alloc);
    VATTR_WANTED(&va, va_mode);
    VATTR_WANTED(&va, va_nlink);
    VATTR_WANTED(&va, va_access_time);
    VATTR_WANTED(&va, va_modify_time);
    VATTR_WANTED(&va, va_change_time);
    const int error = vnode_getattr(f->vnode, &va, context());
    vnode_put(f->vnode);
    if (!error) {
        out = {va.va_fileid, va.va_data_size, (va.va_total_alloc + 511) / 512,
               uint32_t(va.va_mode | S_IFREG), uint32_t(va.va_nlink),
               uint32_t(va.va_access_time.tv_sec), uint32_t(va.va_access_time.tv_nsec),
               uint32_t(va.va_modify_time.tv_sec), uint32_t(va.va_modify_time.tv_nsec),
               uint32_t(va.va_change_time.tv_sec), uint32_t(va.va_change_time.tv_nsec)};
    }
    return wireError(error);
}

int Storage::flush(uint32_t fd) {
    auto *f = file(fd);
    if (!f || vnode_getwithvid(f->vnode, f->vid)) return wireError(EBADF);
    const int error = flushVnode(f->vnode);
    vnode_put(f->vnode);
    return wireError(error);
}

int Storage::remove(const Path &path) {
    vnode_t dir;
    const char *leaf;
    int error = parent(path, dir, leaf);
    if (error) return wireError(error);
    nameidata nd = {};
    leafLookup(nd, DELETE, OP_UNLINK, LOCKPARENT, leaf, dir);
    error = namei(&nd);
    if (!error) {
        error = nd.ni_vp ? checkVnode(nd.ni_vp, false) : ENOENT;
        if (!error && vnode_mount(nd.ni_vp) != vnode_mount(dir)) error = EXDEV;
        if (!error) error = VNOP_REMOVE(nd.ni_dvp, nd.ni_vp, &nd.ni_cnd, 0, context());
        finishLookup(nd);
    }
    vnode_put(dir);
    return wireError(error);
}

int Storage::rename(const Path &from, const Path &to) {
    vnode_t fromDir, toDir;
    const char *fromLeaf, *toLeaf;
    int error = parent(from, fromDir, fromLeaf);
    if (error) return wireError(error);
    error = parent(to, toDir, toLeaf);
    if (error) {
        vnode_put(fromDir);
        return wireError(error);
    }
    nameidata src = {}, dst = {};
    leafLookup(src, DELETE, OP_RENAME, WANTPARENT, fromLeaf, fromDir);
    leafLookup(dst, RENAME, OP_RENAME, LOCKPARENT | NOCACHE, toLeaf, toDir);
    error = namei(&src);
    if (!error) {
        error = src.ni_vp ? checkVnode(src.ni_vp, false) : ENOENT;
        if (!error) error = namei(&dst);
        if (!error) {
            const auto mount = vnode_mount(fromDir);
            if (vnode_mount(src.ni_vp) != mount || vnode_mount(toDir) != mount) error = EXDEV;
            if (!error && dst.ni_vp) {
                error = vnode_mount(dst.ni_vp) == mount ? checkVnode(dst.ni_vp, false) : EXDEV;
            }
            if (!error && src.ni_vp != dst.ni_vp)
                error = VNOP_RENAME(src.ni_dvp, src.ni_vp, &src.ni_cnd, dst.ni_dvp, dst.ni_vp, &dst.ni_cnd, context());
            finishLookup(dst);
        }
        finishLookup(src);
    }
    vnode_put(toDir);
    vnode_put(fromDir);
    return wireError(error);
}

int Storage::readPath(const Path &path, int32_t offset, uint8_t *to, uint32_t count, uint32_t &done) {
    vnode_t vp;
    const int error = openFile(path, FREAD, vp);
    if (error) return wireError(error);
    const int ioError = transfer(vp, UIO_READ, to, count, uint32_t(offset), done);
    const int closeError = vnode_close(vp, FREAD, context());
    return wireError(ioError ? ioError : closeError);
}

int Storage::tempFile(const Path &path, Path &temp, vnode_t &vp) {
    for (unsigned attempt = 0; attempt != 32; ++attempt) {
        const int bytes = snprintf(temp.bytes, sizeof(temp.bytes), "%s.tmp%u", path.bytes, ++tempCounter_);
        if (bytes < 0 || size_t(bytes) >= sizeof(temp.bytes)) return ENAMETOOLONG;
        const int error = openFile(temp, FWRITE | O_CREAT | O_EXCL, vp);
        if (error != EEXIST) return error;
    }
    return EEXIST;
}

int Storage::backupFile(const Path &path) {
    vnode_t source;
    int error = openFile(path, FREAD, source);
    if (error) return error == ENOENT ? 0 : wireError(error);

    Path backup, temp;
    vnode_t target = nullptr;
    uint64_t size = 0;
    constexpr uint32_t kChunk = 4096;
    uint8_t *buffer = nullptr;
    error = fileSize(source, size);
    if (!error && size > listener::kBackupMax) error = EFBIG;
    if (!error && strlcpy(backup.bytes, path.bytes, sizeof(backup.bytes)) + sizeof(".bak") > sizeof(backup.bytes))
        error = ENAMETOOLONG;
    if (!error) strlcat(backup.bytes, ".bak", sizeof(backup.bytes));
    if (!error && size && !(buffer = static_cast<uint8_t *>(IOMallocData(kChunk)))) error = ENOMEM;
    if (!error) error = tempFile(path, temp, target);
    for (uint64_t offset = 0; !error && offset < size;) {
        const uint32_t count = size - offset > kChunk ? kChunk : uint32_t(size - offset);
        uint32_t read = 0, written = 0;
        error = transfer(source, UIO_READ, buffer, count, offset, read);
        if (!error && read != count) error = EIO;
        if (!error) error = transfer(target, UIO_WRITE, buffer, read, offset, written);
        if (!error && written != read) error = EIO;
        offset += written;
    }
    if (buffer) {
        wire::wipe(buffer, kChunk);
        IOFreeData(buffer, kChunk);
    }
    vnode_close(source, FREAD, context());
    if (target) {
        if (!error) error = flushVnode(target);
        const int closed = vnode_close(target, FWRITE, context());
        if (!error) error = closed;
    }
    int result = wireError(error);
    if (!result) result = rename(temp, backup);
    if (result && target) remove(temp);
    return result;
}

int Storage::writePath(const Path &path, int32_t offset, const uint8_t *from, uint32_t count, bool backup, uint32_t &done) {
    if (backup) {
        const int result = backupFile(path);
        if (result) return result;
    }
    Path temp;
    vnode_t vp;
    int error = offset ? openFile(path, FWRITE | O_CREAT, vp) : tempFile(path, temp, vp);
    if (error) return wireError(error);

    error = transfer(vp, UIO_WRITE, const_cast<uint8_t *>(from), count, uint32_t(offset), done);
    if (!error && done != count) error = EIO;
    if (!error) error = flushVnode(vp);
    const int closed = vnode_close(vp, FWRITE, context());
    if (!error) error = closed;
    int result = wireError(error);
    if (!offset) {
        if (!result) result = rename(temp, path);
        if (result) remove(temp);
    }
    return result;
}

} // namespace pianofp
