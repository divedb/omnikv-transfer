// LD_PRELOAD experiment for docs/PERF_ANALYSIS.md. Not part of the library
// and never built by it: it changes how omnikv-transfer's 64 KiB writes reach
// the kernel, without touching the repository's code.
//
// asio::write(..., transfer_exactly(n)) hands the socket one 64 KiB
// write_some at a time (asio::detail::default_max_transfer_size). This shim
// keeps those 64 KiB buffers aside and hands them to the kernel together, in
// one sendmsg with many iovecs, as soon as any other write arrives on the
// same socket (the next frame's 16 B header), when MAX_STASH buffers are
// pending, or when the socket is shut down or closed. Nothing is copied, only
// pointers are gathered, and the order of the bytes on the connection is
// unchanged.
//
//   GATHER_CHUNK   bytes per buffered call           (65536)
//   MAX_STASH      buffers gathered per sendmsg      (1024 = IOV_MAX)
//   GATHER_LOG     file that receives the counters at exit
//
// A buffered call reports success before the kernel has seen its bytes, so
// the completion of a frame is reported up to one gathered batch early. For
// the throughput of a loop that is irrelevant; for single-transfer latency
// it is not.

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static ssize_t (*next_sendmsg)(int, const struct msghdr *, int);
static ssize_t (*next_sendto)(int, const void *, size_t, int, const struct sockaddr *, socklen_t);
static ssize_t (*next_send)(int, const void *, size_t, int);
static ssize_t (*next_write)(int, const void *, size_t);
static int (*next_close)(int);
static int (*next_shutdown)(int, int);

// Recursive: the error path and the exit log write to stderr or a file,
// and those writes pass through the write() hook below.
static pthread_mutex_t mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static struct iovec stash[IOV_MAX];
static int stash_fd = -1;
static size_t stash_count;
static size_t chunk = 65536, max_stash = IOV_MAX;
static unsigned long hits, flushes, syscalls, bytes;

static void resolve(void) {
    next_sendmsg = dlsym(RTLD_NEXT, "sendmsg");
    next_sendto = dlsym(RTLD_NEXT, "sendto");
    next_send = dlsym(RTLD_NEXT, "send");
    next_write = dlsym(RTLD_NEXT, "write");
    next_close = dlsym(RTLD_NEXT, "close");
    next_shutdown = dlsym(RTLD_NEXT, "shutdown");
    const char *s;
    if ((s = getenv("GATHER_CHUNK")) && *s) chunk = strtoul(s, NULL, 0);
    if ((s = getenv("MAX_STASH")) && *s) max_stash = strtoul(s, NULL, 0);
    if (max_stash > IOV_MAX || max_stash == 0) max_stash = IOV_MAX;
}

__attribute__((constructor)) static void init(void) { resolve(); }

static void log_counts(const char *how) {
    const char *path = getenv("GATHER_LOG");
    if (!path || !*path) return;
    FILE *f = fopen(path, "a");
    if (!f) return;
    fprintf(f, "%s: buffered_calls %lu (%lu bytes) in %lu sendmsg syscalls, %lu batches; "
               "chunk %zu, max_stash %zu\n", how, hits, bytes, syscalls, flushes, chunk, max_stash);
    fclose(f);
}

// Hands the pending buffers to the kernel. 0 on success, else -errno.
static int flush_locked(void) {
    if (stash_count == 0) return 0;
    size_t first = 0, offset = 0;
    while (first < stash_count) {
        struct iovec iov[IOV_MAX];
        int count = 0;
        for (size_t i = first; i < stash_count; i++) {
            size_t skip = i == first ? offset : 0;
            if (stash[i].iov_len > skip) {
                iov[count].iov_base = (char *)stash[i].iov_base + skip;
                iov[count].iov_len = stash[i].iov_len - skip;
                count++;
            }
        }
        struct msghdr msg;
        memset(&msg, 0, sizeof msg);
        msg.msg_iov = iov;
        msg.msg_iovlen = count;
        ssize_t sent = next_sendmsg(stash_fd, &msg, MSG_NOSIGNAL);
        if (sent < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd p = {stash_fd, POLLOUT, 0};
                poll(&p, 1, -1);
                continue;
            }
            int error = errno;
            size_t dropped = stash_count - first;
            stash_count = 0;
            fprintf(stderr, "gather_send: sendmsg failed: %s; %zu buffers dropped\n",
                    strerror(error), dropped);
            return -error;
        }
        syscalls++;
        while (sent > 0 && first < stash_count) {
            size_t left = stash[first].iov_len - offset;
            if ((size_t)sent >= left) {
                sent -= left;
                first++;
                offset = 0;
            } else {
                offset += (size_t)sent;
                sent = 0;
            }
        }
    }
    stash_count = 0;
    flushes++;
    return 0;
}

__attribute__((destructor)) static void finish(void) {
    pthread_mutex_lock(&mu);
    flush_locked();
    log_counts("exit");
    pthread_mutex_unlock(&mu);
}

// What happens to a single-buffer send on a socket: 1 = buffered (the caller
// is told it succeeded), 0 = go ahead with the real call, -errno = the batch
// that had to go out first failed.
static int stage(int fd, const void *data, size_t length, int eligible) {
    if (eligible && length == chunk && (stash_fd == -1 || stash_fd == fd)) {
        if (stash_count >= max_stash) {
            int error = flush_locked();
            if (error) return error;
        }
        if (stash_fd == -1) stash_fd = fd;
        stash[stash_count].iov_base = (void *)data;
        stash[stash_count].iov_len = length;
        stash_count++;
        hits++;
        bytes += length;
        return 1;
    }
    return flush_locked();
}

// The real call runs after the unlock; only the TCP backend's worker thread
// writes on the data socket, so nothing can slip in between.
#define WRAP(name, prototype, eligible, call)                    \
    ssize_t name prototype {                                     \
        if (!next_sendmsg) resolve();                            \
        pthread_mutex_lock(&mu);                                 \
        int result = stage(fd, data, length, eligible);          \
        pthread_mutex_unlock(&mu);                               \
        if (result < 0) {                                        \
            errno = -result;                                     \
            return -1;                                           \
        }                                                        \
        return result == 1 ? (ssize_t)length : call;             \
    }

WRAP(send, (int fd, const void *data, size_t length, int flags),
     !(flags & ~(MSG_NOSIGNAL | MSG_DONTWAIT)), next_send(fd, data, length, flags))
WRAP(sendto, (int fd, const void *data, size_t length, int flags,
              const struct sockaddr *to, socklen_t tolen),
     to == NULL && !(flags & ~(MSG_NOSIGNAL | MSG_DONTWAIT)),
     next_sendto(fd, data, length, flags, to, tolen))

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags) {
    int one = msg->msg_iovlen == 1 && msg->msg_name == NULL;
    if (!next_sendmsg) resolve();
    pthread_mutex_lock(&mu);
    int result = stage(fd, one ? msg->msg_iov[0].iov_base : NULL, one ? msg->msg_iov[0].iov_len : 0,
                       !(flags & ~(MSG_NOSIGNAL | MSG_DONTWAIT)));
    pthread_mutex_unlock(&mu);
    if (result < 0) {
        errno = -result;
        return -1;
    }
    return result == 1 ? (ssize_t)msg->msg_iov[0].iov_len : next_sendmsg(fd, msg, flags);
}

// ASIO sends through the send family; write() only matters to keep the
// order if something else writes on the same socket.
WRAP(write, (int fd, const void *data, size_t length), fd == stash_fd, next_write(fd, data, length))

int close(int fd) {
    if (!next_close) resolve();
    pthread_mutex_lock(&mu);
    if (fd == stash_fd) {
        flush_locked();
        stash_fd = -1;
    }
    pthread_mutex_unlock(&mu);
    return next_close(fd);
}

int shutdown(int fd, int how) {
    if (!next_shutdown) resolve();
    pthread_mutex_lock(&mu);
    if (fd == stash_fd) flush_locked();
    pthread_mutex_unlock(&mu);
    return next_shutdown(fd, how);
}
