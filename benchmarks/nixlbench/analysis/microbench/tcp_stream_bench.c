// tcp_stream_bench: plain-socket replica of the write patterns behind
// docs/PERF_ANALYSIS.md. Two threads of one process over loopback TCP, the
// sender pinned like the benchmark's initiator and the receiver like its
// target, TCP_NODELAY on both ends. It exists to separate what the kernel's
// TCP path costs from what a library adds on top.
//
// The sender streams `iters` messages, each an optional 16 B header followed
// by the payload: either in one send() (chunk 0), or in chunk-byte send()
// calls, which is what asio::write(..., transfer_exactly(n)) does with a
// 64 KiB chunk. The receiver reads each message straight into the
// destination, asking for recv_chunk bytes at a time (0: all that remains).
// Source and destination rotate through a window, as nixlbench's buffers do.
//
//   tcp_stream_bench -s msg_size -c chunk -n iters [-r recv_chunk] [-H]
//                     [-w window] [-W warmup] [-C sender_cpu,recv_cpu]
//
// Prints one line: GB/s over the timed messages, and CPU seconds per GiB of
// each thread (CLOCK_THREAD_CPUTIME_ID), which is what analyze_run.py reports
// for the real runs.

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static struct {
    size_t msg, chunk, rchunk, window;
    long iters, warmup;
    int header, sender_cpu, recv_cpu;
} cfg = {0, 0, 0, 256u << 20, 0, 16, 0, 8, 4};

static unsigned char *src, *dst;
static double receiver_cpu;

static void pin(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof set, &set)) perror("setaffinity");
}

static double thread_cpu(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void read_all(int fd, void *p, size_t n) {
    while (n) {
        ssize_t k = recv(fd, p, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) {
            perror("recv");
            exit(1);
        }
        p = (char *)p + k;
        n -= (size_t)k;
    }
}

static void send_all(int fd, const void *p, size_t n) {
    while (n) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (k <= 0) {
            perror("send");
            exit(1);
        }
        p = (const char *)p + k;
        n -= (size_t)k;
    }
}

static size_t offset_of(long i) {
    size_t slots = cfg.window / cfg.msg;
    return (size_t)(i % (long)slots) * cfg.msg;
}

static void *receive(void *arg) {
    int listener = (int)(intptr_t)arg, one = 1;
    pin(cfg.recv_cpu);
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) {
        perror("accept");
        exit(1);
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    double t0 = 0;
    for (long i = 0; i < cfg.iters + cfg.warmup; i++) {
        if (i == cfg.warmup) t0 = thread_cpu();
        size_t len = cfg.msg;
        if (cfg.header) {
            unsigned char header[16];
            read_all(fd, header, sizeof header);
            memcpy(&len, header + 8, 8);
        }
        unsigned char *out = dst + offset_of(i);
        size_t done = 0;
        while (done < len) {
            size_t want = cfg.rchunk ? cfg.rchunk : len;
            if (want > len - done) want = len - done;
            ssize_t k = recv(fd, out + done, want, 0);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) {
                perror("recv");
                exit(1);
            }
            done += (size_t)k;
        }
    }
    receiver_cpu = thread_cpu() - t0;
    return NULL;
}

int main(int argc, char **argv) {
    int option;
    while ((option = getopt(argc, argv, "s:c:n:r:HSw:W:C:")) != -1) {
        switch (option) {
            case 's': cfg.msg = strtoul(optarg, NULL, 0); break;
            case 'c': cfg.chunk = strtoul(optarg, NULL, 0); break;
            case 'n': cfg.iters = strtol(optarg, NULL, 0); break;
            case 'r': cfg.rchunk = strtoul(optarg, NULL, 0); break;
            case 'H': cfg.header = 1; break;
            case 'w': cfg.window = strtoul(optarg, NULL, 0); break;
            case 'W': cfg.warmup = strtol(optarg, NULL, 0); break;
            case 'C': sscanf(optarg, "%d,%d", &cfg.sender_cpu, &cfg.recv_cpu); break;
            default: return 2;
        }
    }
    if (!cfg.msg || !cfg.iters || cfg.window < cfg.msg) return 2;
    if (posix_memalign((void **)&src, 4096, cfg.window) || posix_memalign((void **)&dst, 4096, cfg.window))
        return 1;
    memset(src, 0xA7, cfg.window);
    memset(dst, 0, cfg.window);   /* first touch */

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address;
    memset(&address, 0, sizeof address);
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = inet_addr("127.0.0.1");
    socklen_t length = sizeof address;
    if (bind(listener, (struct sockaddr *)&address, length) || listen(listener, 1)) {
        perror("bind/listen");
        return 1;
    }
    getsockname(listener, (struct sockaddr *)&address, &length);
    pthread_t thread;
    if (pthread_create(&thread, NULL, receive, (void *)(intptr_t)listener)) return 1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, (struct sockaddr *)&address, length)) {
        perror("connect");
        return 1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    pin(cfg.sender_cpu);

    unsigned char header[16];
    double t0 = 0, cpu0 = 0;
    for (long i = 0; i < cfg.iters + cfg.warmup; i++) {
        if (i == cfg.warmup) {
            t0 = now();
            cpu0 = thread_cpu();
        }
        const unsigned char *in = src + offset_of(i);
        if (cfg.header) {
            uint64_t payload = cfg.msg;
            memset(header, 0, sizeof header);
            memcpy(header + 8, &payload, 8);
            send_all(fd, header, sizeof header);
        }
        if (!cfg.chunk || cfg.chunk >= cfg.msg) {
            send_all(fd, in, cfg.msg);
        } else {
            for (size_t off = 0; off < cfg.msg; off += cfg.chunk)
                send_all(fd, in + off, cfg.chunk < cfg.msg - off ? cfg.chunk : cfg.msg - off);
        }
    }
    double seconds = now() - t0, sender_cpu = thread_cpu() - cpu0;
    pthread_join(thread, NULL);
    double gib = (double)cfg.msg * cfg.iters / (1 << 30);
    printf("msg %zu chunk %zu recv %zu header %d: %.3f GB/s, sender %.3f CPU-s/GiB, receiver %.3f CPU-s/GiB\n",
           cfg.msg, cfg.chunk, cfg.rchunk, cfg.header, (double)cfg.msg * cfg.iters / seconds / 1e9,
           sender_cpu / gib, receiver_cpu / gib);
    close(fd);
    free(src);
    free(dst);
    return 0;
}
