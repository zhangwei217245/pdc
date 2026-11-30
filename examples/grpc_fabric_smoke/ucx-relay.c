#define _POSIX_C_SOURCE 200809L
#include <ucp/api/ucp.h>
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

enum { frame_size = 65536, address_size = 65536 };
static ucp_context_h context;
static ucp_worker_h worker;
static ucp_ep_h endpoint;

static void pause_poll(void)
{
    struct timespec ts = {0, 1000000};
    nanosleep(&ts, NULL);
}

static void check(ucs_status_t status, const char *what)
{
    if (status != UCS_OK) {
        fprintf(stderr, "%s: %s (%d)\n", what, ucs_status_string(status), status);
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

static void open_worker(const char *tls)
{
    ucp_config_t *config;
    check(ucp_config_read(NULL, NULL, &config), "ucp_config_read");
    check(ucp_config_modify(config, "TLS", tls), "limit UCX transports");
    const ucp_params_t params = { .field_mask = UCP_PARAM_FIELD_FEATURES, .features = UCP_FEATURE_TAG };
    ucs_status_t status = ucp_init(&params, config, &context);
    ucp_config_release(config);
    check(status, "ucp_init");
    const ucp_worker_params_t worker_params = {
        .field_mask = UCP_WORKER_PARAM_FIELD_THREAD_MODE, .thread_mode = UCS_THREAD_MODE_SINGLE
    };
    check(ucp_worker_create(context, &worker_params, &worker), "ucp_worker_create");
}

static void exchange_address(const char *directory, int side)
{
    char mine[4096], other[4096], tmp[4096];
    syscheck(snprintf(mine, sizeof(mine), "%s/%d.addr", directory, side) < (int)sizeof(mine), "address path");
    syscheck(snprintf(other, sizeof(other), "%s/%d.addr", directory, 1-side) < (int)sizeof(other), "peer path");
    syscheck(snprintf(tmp, sizeof(tmp), "%s/%d.%ld.tmp", directory, side, (long)getpid()) < (int)sizeof(tmp), "temp path");
    ucp_address_t *local;
    size_t size;
    check(ucp_worker_get_address(worker, &local, &size), "ucp_worker_get_address");
    unsigned char addr[address_size];
    syscheck(size > 0 && size < sizeof(addr), "local address size");
    FILE *f = fopen(tmp, "wb");
    syscheck(f != NULL, "fopen temp");
    syscheck(fwrite(local, 1, size, f) == size && fclose(f) == 0, "write address");
    ucp_worker_release_address(worker, local);
    syscheck(rename(tmp, mine) == 0, "publish address");
    for (unsigned ticks = 0;; ticks++) {
        f = fopen(other, "rb");
        if (f) break;
        syscheck(errno == ENOENT && ticks < 10000, "wait peer address");
        pause_poll();
    }
    size = fread(addr, 1, sizeof(addr), f);
    syscheck(!ferror(f) && feof(f) && size > 0 && fclose(f) == 0, "read peer address");
    const ucp_ep_params_t params = {
        .field_mask = UCP_EP_PARAM_FIELD_REMOTE_ADDRESS,
        .address = (const ucp_address_t *)addr
    };
    check(ucp_ep_create(worker, &params, &endpoint), "ucp_ep_create");
}

/* Query after an actual receive, once wireup selected lanes. Never infer the
 * data path just from the UCX_TLS setting. Keep stdout binary-only. */
static void report_lanes(unsigned side)
{
    ucp_transport_entry_t entries[64] = {0};
    const unsigned capacity = sizeof(entries) / sizeof(entries[0]);
    ucp_ep_attr_t attr = {
        .field_mask = UCP_EP_ATTR_FIELD_TRANSPORTS,
        .transports = {
            .entries = entries, .num_entries = capacity, .entry_size = sizeof(entries[0])
        }
    };
    check(ucp_ep_query(endpoint, &attr), "ucp_ep_query transports");
    bool shared = false;
    if (attr.transports.num_entries > capacity) {
        fprintf(stderr, "too many UCX lanes to verify\n");
        exit(1);
    }
    for (unsigned i = 0; i < attr.transports.num_entries; ++i) {
        const char *name = entries[i].transport_name;
        if (name && (!strcmp(name, "sysv") || !strcmp(name, "posix"))) {
            shared = true;
        } else if (!name || strcmp(name, "self")) {
            fprintf(stderr, "unexpected UCX transport: %s\n", name ? name : "(null)");
            exit(1);
        }
        fprintf(stderr, "UCX_ENDPOINT side=%u pid=%ld transport=%s device=%s\n",
                side, (long)getpid(), name, entries[i].device_name ? entries[i].device_name : "(unknown)");
    }
    if (!shared) {
        fprintf(stderr, "no shared-memory lane on the UCX endpoint\n");
        exit(1);
    }
}

static unsigned received_length;
static bool rx_done;

static void receive_cb(void *request, ucs_status_t status, const ucp_tag_recv_info_t *info, void *user_data)
{
    (void)request;
    (void)user_data;
    check(status, "UCX data receive");
    received_length = info->length;
    rx_done = true;
}

static ucs_status_ptr_t start_receive(void *output, size_t size, ucp_tag_t tag)
{
    const ucp_request_param_t p = {
        .op_attr_mask = UCP_OP_ATTR_FIELD_CALLBACK | UCP_OP_ATTR_FLAG_NO_IMM_CMPL,
        .cb.recv = receive_cb,
    };
    ucs_status_ptr_t request = ucp_tag_recv_nbx(worker, output, size, tag, UINT64_MAX, &p);
    if (UCS_PTR_IS_ERR(request)) check(UCS_PTR_STATUS(request), "ucp_tag_recv_nbx");
    return request;
}

static ucs_status_ptr_t start_send(const void *input, size_t size, ucp_tag_t tag)
{
    const ucp_request_param_t p = {0};
    ucs_status_ptr_t request = ucp_tag_send_nbx(endpoint, input, size, tag, &p);
    if (UCS_PTR_IS_ERR(request)) check(UCS_PTR_STATUS(request), "ucp_tag_send_nbx");
    return request;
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
    if (argc != 4 || strcmp(argv[1], "ucx") ||
         (strcmp(argv[3], "0") && strcmp(argv[3], "1"))) {
        fprintf(stderr, "usage: %s ucx private-rendezvous-dir {0|1}\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    open_worker("posix,sysv,self");
    exchange_address(argv[2], argv[3][0] == '1');
    nonblocking(STDIN_FILENO);
    nonblocking(STDOUT_FILENO);

    unsigned char input[frame_size], output[frame_size];
    ucs_status_ptr_t request_tx = NULL, request_rx = NULL;
    ucp_tag_t send_tag = 1, receive_tag = 1;
    bool sent_eof = false, got_eof = false, stdout_closed = false, lanes_reported = false;
    size_t out_len = 0, out_pos = 0;
    while (!(sent_eof && !request_tx && got_eof && out_pos == out_len)) {
        bool progressed = ucp_worker_progress(worker);
        if (request_tx) {
            ucs_status_t status = ucp_request_check_status(request_tx);
            if (status != UCS_INPROGRESS) {
                check(status, "UCX data send");
                ucp_request_free(request_tx);
                request_tx = NULL;
                progressed = true;
            }
        }
        if (rx_done) {
            if (request_rx) ucp_request_free(request_rx);
            request_rx = NULL;
            rx_done = false;
            if (!received_length || received_length > sizeof(output) || output[0] > 1 ||
                (output[0] == 1 && received_length != 1)) {
                fprintf(stderr, "invalid relay frame\n");
                return 1;
            }
            if (!lanes_reported) {
                report_lanes(argv[3][0] == '1');
                lanes_reported = true;
            }
            got_eof = output[0] == 1;
            out_pos = 1;
            out_len = received_length;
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
        if (!got_eof && !request_rx && out_pos == out_len) {
            request_rx = start_receive(output, sizeof(output), receive_tag++);
            progressed = true;
        }
        if (!sent_eof && !request_tx) {
            const ssize_t n = read(STDIN_FILENO, input + 1, sizeof(input) - 1);
            if (n < 0) syscheck(transient_io(), "read stdin");
            else {
                input[0] = n == 0;
                request_tx = start_send(input, 1 + (size_t)n, send_tag++);
                sent_eof = n == 0;
                progressed = true;
            }
        }
        if (!progressed) pause_poll();
    }
    const ucp_request_param_t close_params = {0};
    ucs_status_ptr_t close_request = ucp_ep_close_nbx(endpoint, &close_params);
    if (UCS_PTR_IS_ERR(close_request)) check(UCS_PTR_STATUS(close_request), "ucp_ep_close_nbx");
    if (close_request) {
        ucs_status_t status;
        do {
            ucp_worker_progress(worker);
            status = ucp_request_check_status(close_request);
        } while (status == UCS_INPROGRESS);
        ucp_request_free(close_request);
        check(status, "UCX close completion");
    }
    ucp_worker_destroy(worker);
    ucp_cleanup(context);
    return 0;
}
