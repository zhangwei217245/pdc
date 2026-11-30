#define _POSIX_C_SOURCE 200809L
#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_eq.h>
#include <rdma/fi_errno.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { frame_size = 65536, address_size = 1024 };
static struct fid_fabric *fabric;
static struct fid_domain *domain;
static struct fid_av *av;
static struct fid_cq *rx, *tx;
static struct fid_ep *ep;
static struct fi_info *info;

static void pause_poll(void)
{
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
}

static void check(int rc, const char *what)
{
    if (rc < 0) {
        fprintf(stderr, "%s: %s (%d)\n", what, fi_strerror(-rc), rc);
        exit(1);
    }
}

static void syscheck(bool good, const char *what)
{
    if (!good) {
        perror(what);
        exit(1);
    }
}

static void close_objects(void)
{
    if (ep) fi_close(&ep->fid);
    if (rx) fi_close(&rx->fid);
    if (tx) fi_close(&tx->fid);
    if (av) fi_close(&av->fid);
    if (domain) fi_close(&domain->fid);
    if (fabric) fi_close(&fabric->fid);
    if (info) fi_freeinfo(info);
}

static void open_endpoint(const char *provider)
{
    struct fi_info *hints = fi_allocinfo();
    if (!hints) exit(1);
    hints->caps = FI_MSG;
    hints->ep_attr->type = FI_EP_RDM;
    hints->tx_attr->msg_order = FI_ORDER_SAS;
    hints->fabric_attr->prov_name = strdup(provider);
    if (!hints->fabric_attr->prov_name) exit(1);
    int rc = fi_getinfo(FI_VERSION(2, 1), NULL, NULL, 0, hints, &info);
    fi_freeinfo(hints);
    check(rc, "fi_getinfo");
    if (strcmp(info->fabric_attr->prov_name, provider) != 0 ||
         (info->domain_attr->mr_mode & FI_MR_LOCAL) || info->ep_attr->max_msg_size < frame_size ||
         !(info->tx_attr->msg_order & FI_ORDER_SAS)) {
        fprintf(stderr, "Provider %s does not support this bounded unregistered relay\n", provider);
        exit(1);
    }
    check(fi_fabric(info->fabric_attr, &fabric, NULL), "fi_fabric");
    check(fi_domain(fabric, info, &domain, NULL), "fi_domain");
    struct fi_av_attr av_attr = { .type = FI_AV_TABLE, .count = 1 };
    struct fi_cq_attr cq_attr = { .size = 8, .format = FI_CQ_FORMAT_MSG, .wait_obj = FI_WAIT_NONE };
    check(fi_av_open(domain, &av_attr, &av, NULL), "fi_av_open");
    check(fi_cq_open(domain, &cq_attr, &rx, NULL), "fi_cq_open(rx)");
    check(fi_cq_open(domain, &cq_attr, &tx, NULL), "fi_cq_open(tx)");
    check(fi_endpoint(domain, info, &ep, NULL), "fi_endpoint");
    check(fi_ep_bind(ep, &av->fid, 0), "fi_ep_bind(av)");
    check(fi_ep_bind(ep, &rx->fid, FI_RECV), "fi_ep_bind(rx)");
    check(fi_ep_bind(ep, &tx->fid, FI_TRANSMIT), "fi_ep_bind(tx)");
    check(fi_enable(ep), "fi_enable");
}

static fi_addr_t exchange_address(const char *directory, int side)
{
    char mine[4096], other[4096], tmp[4096];
    syscheck(snprintf(mine, sizeof(mine), "%s/%d.addr", directory, side) < (int)sizeof(mine), "address path");
    syscheck(snprintf(other, sizeof(other), "%s/%d.addr", directory, 1-side) < (int)sizeof(other), "peer path");
    syscheck(snprintf(tmp, sizeof(tmp), "%s/%d.%ld.tmp", directory, side, (long)getpid()) < (int)sizeof(tmp), "temp path");
    unsigned char addr[address_size];
    size_t size = sizeof(addr);
    check(fi_getname(&ep->fid, addr, &size), "fi_getname");
    FILE *f = fopen(tmp, "wb");
    syscheck(f != NULL, "fopen temp");
    syscheck(fwrite(addr, 1, size, f) == size && fclose(f) == 0, "write address");
    syscheck(rename(tmp, mine) == 0, "publish address");
    for (unsigned ticks = 0;; ticks++) {
        f = fopen(other, "rb");
        if (f) break;
        syscheck(errno == ENOENT && ticks < 10000, "wait peer address");
        pause_poll();
    }
    size = fread(addr, 1, sizeof(addr), f);
    syscheck(!ferror(f) && feof(f) && size > 0 && fclose(f) == 0, "read peer address");
    fi_addr_t peer;
    const int n = fi_av_insert(av, addr, 1, &peer, 0, NULL);
    check(n, "fi_av_insert");
    if (n != 1) {
        fprintf(stderr, "peer address was not inserted\n");
        exit(1);
    }
    return peer;
}

static int read_cq(struct fid_cq *cq, struct fi_cq_msg_entry *entry)
{
    const ssize_t rc = fi_cq_read(cq, entry, 1);
    if (rc == -FI_EAGAIN) return 0;
    if (rc == -FI_EAVAIL) {
        struct fi_cq_err_entry err = {0};
        check(fi_cq_readerr(cq, &err, 0), "fi_cq_readerr");
        fprintf(stderr, "fabric completion failed: %s (provider %d)\n", fi_strerror(err.err), err.prov_errno);
        exit(1);
    }
    check(rc, "fi_cq_read");
    return rc;
}

static bool transient_io(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
}

static void nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    syscheck(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0, "fcntl nonblocking");
}

int main(int argc, char **argv)
{
    if (argc != 4 || strcmp(argv[1], "shm") ||
         (strcmp(argv[3], "0") && strcmp(argv[3], "1"))) {
        fprintf(stderr, "usage: %s shm private-rendezvous-dir {0|1}\n", argv[0]);
        return 2;
    }
    if (atexit(close_objects) != 0) return 1;
    signal(SIGPIPE, SIG_IGN);
    open_endpoint(argv[1]);
    fi_addr_t peer = exchange_address(argv[2], argv[3][0] == '1');
    nonblocking(STDIN_FILENO);
    nonblocking(STDOUT_FILENO);

    unsigned char input[frame_size], output[frame_size];
    struct fi_context recv_ctx = {0}, send_ctx = {0};
    bool sending = false, receiving = false, sent_eof = false, got_eof = false, stdout_closed = false;
    size_t in_len = 0, out_len = 0, out_pos = 0;
    while (!(sent_eof && !sending && got_eof && out_pos == out_len)) {
        struct fi_cq_msg_entry entry;
        bool progressed = false;
        if (read_cq(tx, &entry)) { sending = false; progressed = true; }
        if (read_cq(rx, &entry)) {
            receiving = false;
            if (!entry.len || entry.len > sizeof(output) || output[0] > 1 ||
                (output[0] == 1 && entry.len != 1)) {
                fprintf(stderr, "invalid relay frame\n");
                return 1;
            }
            got_eof = output[0] == 1;
            out_pos = 1;
            out_len = entry.len;
            progressed = true;
        }
        if (out_pos < out_len) {
            ssize_t wrote = write(STDOUT_FILENO, output + out_pos, out_len - out_pos);
            if (wrote > 0) { out_pos += (size_t)wrote; progressed = true; }
            else if (wrote < 0) syscheck(transient_io(), "write stdout");
        }
        if (got_eof && !stdout_closed && out_pos == out_len) {
            syscheck(close(STDOUT_FILENO) == 0, "close stdout");
            stdout_closed = true;
        }
        if (!got_eof && !receiving && out_pos == out_len) {
            int rc = fi_recv(ep, output, sizeof(output), NULL, FI_ADDR_UNSPEC, &recv_ctx);
            if (rc != -FI_EAGAIN) { check(rc, "fi_recv"); receiving = true; progressed = true; }
        }
        if (!sent_eof && !sending) {
            if (!in_len) {
                const ssize_t n = read(STDIN_FILENO, input + 1, sizeof(input) - 1);
                if (n < 0) syscheck(transient_io(), "read stdin");
                else {
                    input[0] = n == 0;
                    in_len = 1 + (size_t)n;
                    progressed = true;
                }
            }
            if (in_len) {
                const int rc = fi_send(ep, input, in_len, NULL, peer, &send_ctx);
                if (rc != -FI_EAGAIN) {
                    check(rc, "fi_send");
                    sending = true;
                    sent_eof = input[0] == 1;
                    in_len = 0;
                    progressed = true;
                }
            }
        }
        if (!progressed) pause_poll();
    }
    return 0;
}
