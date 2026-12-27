#include "responder.h"

#include "crc32.h"
#include "file_ops.h"
#include "functionfs_descriptors.h"
#include "io_utils.h"
#include "protocol.h"
#include "shell_exec.h"
#ifdef EPASS_OPERATOR_CATALOG
#include <epass_operator_client.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <linux/usb/functionfs.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define USB_RESPONDER_MAX_PAYLOAD (8u * 1024u * 1024u)
#define USB_RESPONDER_IO_CHUNK (16u * 1024u)
#define USB_RESPONDER_RX_WAIT_LOG_MS 5000
/* rx 缓冲里躺着半截帧、且这么久没等到后续字节：对端多半已中止重连（Chrome
 * 刷新页面不会 reset 设备），残留字节会让新会话永远错位，丢掉重新对帧。
 * 正常传输中单帧内部的间隔是毫秒级，不会误伤。 */
#define USB_RESPONDER_RX_STALE_MS 5000
/* 兜底：一帧从开始等到现在还没凑齐就整体作废。单靠读间隔不够——full-speed
 * 下 64 倍数的半截帧没有短包收尾，会积在内核 read 请求里，跟重连后新请求的
 * 字节合并成一次读返回，用户态看不到间隔。正常帧毫秒级就齐，10s 只有踩到
 * 陈旧半帧才会触发。 */
#define USB_RESPONDER_FRAME_STALE_MS 10000

typedef struct responder_runtime {
    usb_responder_config_t cfg;
    usb_responder_file_ops_t files;
    int ep0_fd;
    int ep_in_fd;
    int ep_out_fd;
    uint8_t* rx_buf;
    size_t rx_size;
    size_t rx_cap;
    bool rx_resynced; /* rx_read_some 刚丢过 stale 缓冲，帧解析须从头再来 */
    bool ep_shutdown;
} responder_runtime_t;

static uint32_t read_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t read_le64(const uint8_t* p) {
    return read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static uint16_t read_le16(const uint8_t* p) {
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static const char* msg_type_name(uint16_t type) {
    switch ((usb_responder_msg_type_t)type) {
    case USB_RESPONDER_MSG_HELLO:
        return "HELLO";
    case USB_RESPONDER_MSG_STATUS:
        return "STATUS";
    case USB_RESPONDER_MSG_ERROR:
        return "ERROR";
    case USB_RESPONDER_MSG_FILE_PUT_BEGIN:
        return "FILE_PUT_BEGIN";
    case USB_RESPONDER_MSG_FILE_PUT_CHUNK:
        return "FILE_PUT_CHUNK";
    case USB_RESPONDER_MSG_FILE_PUT_END:
        return "FILE_PUT_END";
    case USB_RESPONDER_MSG_PUT_BEGIN_V2:
        return "PUT_BEGIN_V2";
    case USB_RESPONDER_MSG_PUT_CHUNK_V2:
        return "PUT_CHUNK_V2";
    case USB_RESPONDER_MSG_PUT_END_V2:
        return "PUT_END_V2";
    case USB_RESPONDER_MSG_PUT_CANCEL_V2:
        return "PUT_CANCEL_V2";
    case USB_RESPONDER_MSG_FILE_GET:
        return "FILE_GET";
    case USB_RESPONDER_MSG_FILE_LIST:
        return "FILE_LIST";
    case USB_RESPONDER_MSG_FILE_DELETE:
        return "FILE_DELETE";
    case USB_RESPONDER_MSG_FILE_RENAME:
        return "FILE_RENAME";
    case USB_RESPONDER_MSG_FILE_MKDIR:
        return "FILE_MKDIR";
    case USB_RESPONDER_MSG_FILE_STAT:
        return "FILE_STAT";
    case USB_RESPONDER_MSG_COMMAND_EXEC:
        return "COMMAND_EXEC";
    case USB_RESPONDER_MSG_COMMAND_RESULT:
        return "COMMAND_RESULT";
    case USB_RESPONDER_MSG_DEVINFO:
        return "DEVINFO";
    default:
        return "UNKNOWN";
    }
}

static void log_frame_header(responder_runtime_t* rt, const char* prefix, const usb_responder_frame_header_t* h) {
    if (!rt->cfg.verbose) {
        return;
    }
    fprintf(stderr, "%s type=%s(%u) req=%u payload=%u flags=0x%08x\n",
            prefix,
            msg_type_name(h->type),
            h->type,
            h->request_id,
            h->payload_len,
            h->flags);
}

static bool open_ep(int* out_fd, const char* mount, const char* name, int flags) {
    char path[512];
    int fd = -1;
    if (snprintf(path, sizeof(path), "%s/%s", mount, name) >= (int)sizeof(path)) {
        return false;
    }
    /* A command (or its background children) must not retain FunctionFS
     * across exec and keep the old mount busy after a mode switch. */
    fd = open(path, flags | O_CLOEXEC);
    if (fd < 0) {
        perror(path);
        return false;
    }
    *out_fd = fd;
    return true;
}

static void close_eps(responder_runtime_t* rt) {
    if (rt->ep_in_fd >= 0) {
        close(rt->ep_in_fd);
        rt->ep_in_fd = -1;
    }
    if (rt->ep_out_fd >= 0) {
        close(rt->ep_out_fd);
        rt->ep_out_fd = -1;
    }
    rt->rx_size = 0;
    rt->ep_shutdown = false;
    /* A read error or HUP can close the endpoints before DISABLE arrives. */
    usb_responder_file_abort_all_uploads(&rt->files);
}

static bool is_ep_shutdown_errno(int err) {
    return err == ESHUTDOWN || err == ENODEV || err == EPIPE || err == ECONNRESET ||
           err == EAGAIN;
}

static bool process_ep0_events(responder_runtime_t* rt, bool* enabled);

/* A blocking FunctionFS read can sleep across reconfiguration and return
 * the new host's first bytes. Consume pending events before joining them
 * to a partial frame or dispatching a request against the old uploads. */
static bool check_ep0_after_read(responder_runtime_t* rt) {
    struct pollfd pfd = { .fd = rt->ep0_fd, .events = POLLIN };
    bool enabled = true;
    int pr;
    do {
        pr = poll(&pfd, 1, 0);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0 || (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
        return false;
    }
    if (pfd.revents & POLLIN) {
        return process_ep0_events(rt, &enabled) && enabled;
    }
    return true;
}

static bool rx_reserve(responder_runtime_t* rt, size_t needed) {
    uint8_t* next = NULL;
    size_t new_cap = rt->rx_cap ? rt->rx_cap : 4096u;

    if (needed <= rt->rx_cap) {
        return true;
    }
    while (new_cap < needed) {
        new_cap *= 2u;
    }
    next = (uint8_t*)realloc(rt->rx_buf, new_cap);
    if (!next) {
        usb_responder_set_last_error("rx buffer oom");
        return false;
    }
    rt->rx_buf = next;
    rt->rx_cap = new_cap;
    return true;
}

static bool rx_read_some(responder_runtime_t* rt) {
    uint8_t* tmp = NULL;
    size_t read_size = USB_RESPONDER_IO_CHUNK;
    ssize_t r = 0;
    int zlp_seen = 0;
    struct timespec wait_start;

    tmp = (uint8_t*)malloc(read_size);
    if (!tmp) {
        usb_responder_set_last_error("rx read buffer oom");
        return false;
    }
    /* 注意这个内核的 f_fs 端点文件没有 .poll，下面的 poll 永远立即返回“可读”，
     * 真正的等待都发生在阻塞 read() 里，所以等待时长要自己掐表。 */
    clock_gettime(CLOCK_MONOTONIC, &wait_start);
    for (;;) {
        struct pollfd pfd;
        int pr = 0;

        pfd.fd = rt->ep_out_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        pr = poll(&pfd, 1, USB_RESPONDER_RX_WAIT_LOG_MS);
        if (pr == 0) {
            if (rt->cfg.verbose) {
                fprintf(stderr, "rx waiting for data buffered=%zu\n", rt->rx_size);
            }
            continue;
        }
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            {
                char msg[256];
                snprintf(msg, sizeof(msg), "ep_out poll: %s", strerror(errno));
                usb_responder_set_last_error(msg);
            }
            free(tmp);
            return false;
        }
        if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
            usb_responder_set_last_error("ep_out poll shutdown");
            rt->ep_shutdown = true;
            free(tmp);
            return false;
        }

        r = read(rt->ep_out_fd, tmp, read_size);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r == 0) {
            /* bulk OUT 上独立的 0 长度包(ZLP)不是断连：主机在帧长为 mps 整数倍时
             * 补的收尾包、或短包收尾后残留的 ZLP，都会让 read() 返回 0。以前一律
             * 当 "ep_out EOF" 拆端点是稳定性 bug——吞掉重读即可。只有连续海量 0 读
             * 才可能是真异常，兜底跳出。 */
            if (++zlp_seen > 4096) {
                usb_responder_set_last_error("ep_out endless ZLP");
                free(tmp);
                return false;
            }
            continue;
        }
        break;
    }
    if (r < 0) {
        char msg[256];
        if (is_ep_shutdown_errno(errno)) {
            rt->ep_shutdown = true;
        }
        snprintf(msg, sizeof(msg), "ep_out read: %s", strerror(errno));
        usb_responder_set_last_error(msg);
        free(tmp);
        return false;
    }
    if (!check_ep0_after_read(rt)) {
        rt->ep_shutdown = true;
        free(tmp);
        return false;
    }
    if (rt->rx_size > 0) {
        struct timespec now;
        long waited_ms;
        clock_gettime(CLOCK_MONOTONIC, &now);
        waited_ms = (now.tv_sec - wait_start.tv_sec) * 1000 +
                    (now.tv_nsec - wait_start.tv_nsec) / 1000000;
        if (waited_ms > USB_RESPONDER_RX_STALE_MS) {
            fprintf(stderr, "rx: drop %zu stale bytes (mid-frame gap %ldms), resync\n",
                    rt->rx_size, waited_ms);
            rt->rx_size = 0;
            rt->rx_resynced = true;
        }
    }
    if (!rx_reserve(rt, rt->rx_size + (size_t)r)) {
        free(tmp);
        return false;
    }
    memcpy(rt->rx_buf + rt->rx_size, tmp, (size_t)r);
    rt->rx_size += (size_t)r;
    free(tmp);
    return true;
}

static long elapsed_ms(const struct timespec* since) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

/* 帧头 MAGIC(0x45504153) 在线上的小端字节序，用于自同步扫描。 */
static const uint8_t RX_MAGIC_LE[4] = {0x53, 0x41, 0x50, 0x45};

/* 流失步后重新对帧：从 rx_buf 偏移 1 起找下一个 MAGIC，丢弃它之前的字节。
 * 找不到完整 MAGIC 时只保留末尾至多 3 字节(可能是跨读边界的半个 MAGIC)，
 * 保证每次至少前进 1 字节、不会卡住。绝不 close_eps——失步是可恢复的。 */
static void rx_resync_to_magic(responder_runtime_t* rt) {
    size_t i;
    if (rt->rx_size <= 1) {
        rt->rx_size = 0;
        return;
    }
    for (i = 1; i + 4 <= rt->rx_size; ++i) {
        if (memcmp(rt->rx_buf + i, RX_MAGIC_LE, 4) == 0) {
            memmove(rt->rx_buf, rt->rx_buf + i, rt->rx_size - i);
            rt->rx_size -= i;
            return;
        }
    }
    {
        size_t keep = rt->rx_size < 3 ? rt->rx_size - 1 : 3;
        size_t drop = rt->rx_size - keep;
        memmove(rt->rx_buf, rt->rx_buf + drop, keep);
        rt->rx_size = keep;
    }
}

/* 从 rx 字节流里解出一帧。关键不变量：**只有真正的端点 shutdown / OOM 才返回 false**
 * （调用方据此才拆端点）。帧内容层面的任何错误——坏 magic、错 version、payload_len
 * 越界、CRC 不符——都视为字节流失步，用 rx_resync_to_magic 就地重新对帧后继续读，
 * 绝不断连。以前这些内容错一律返回 false → close_eps，一次 USB 比特翻转或一次失步就
 * 让设备永久卡死、要重连，正是这个函数是稳定性问题的根。 */
static bool read_frame_buffered(responder_runtime_t* rt, usb_responder_frame_t* out_frame) {
    for (;;) {
        uint32_t payload_len = 0;
        size_t frame_size = 0;
        uint8_t* raw = NULL;
        bool ok = false;
        struct timespec frame_start;

        rt->rx_resynced = false;
        clock_gettime(CLOCK_MONOTONIC, &frame_start);

        /* 1. 凑齐帧头 */
        while (rt->rx_size < USB_RESPONDER_HEADER_SIZE) {
            if (!rx_read_some(rt)) {
                return false;
            }
            if (rt->rx_resynced) {
                break;
            }
            if (rt->rx_size > 0 && rt->rx_size < USB_RESPONDER_HEADER_SIZE &&
                elapsed_ms(&frame_start) > USB_RESPONDER_FRAME_STALE_MS) {
                fprintf(stderr, "rx: drop %zu bytes of stale header, resync\n", rt->rx_size);
                rt->rx_size = 0;
                break;
            }
        }
        if (rt->rx_resynced || rt->rx_size < USB_RESPONDER_HEADER_SIZE) {
            continue; /* 被 stale/resync 打断，重新对帧(重置计时) */
        }

        /* 2. magic/version 不符 → 失步，扫下一个 MAGIC 续读 */
        if (read_le32(rt->rx_buf) != USB_RESPONDER_MAGIC ||
            read_le16(rt->rx_buf + 4) != USB_RESPONDER_VERSION) {
            fprintf(stderr, "rx: bad header magic=0x%08x version=%u buffered=%zu, resync\n",
                    read_le32(rt->rx_buf), read_le16(rt->rx_buf + 4), rt->rx_size);
            rx_resync_to_magic(rt);
            continue;
        }

        /* 3. payload_len 越界 → 长度字段不可信，按失步 resync */
        payload_len = read_le32(rt->rx_buf + 16);
        if (payload_len > USB_RESPONDER_MAX_PAYLOAD) {
            fprintf(stderr, "rx: payload_len=%u too large, resync\n", payload_len);
            rx_resync_to_magic(rt);
            continue;
        }
        frame_size = USB_RESPONDER_HEADER_SIZE + (size_t)payload_len;

        /* 4. 凑齐整帧 */
        while (rt->rx_size < frame_size) {
            if (!rx_read_some(rt)) {
                return false;
            }
            if (rt->rx_resynced) {
                break; /* rx_read_some 丢过 stale 缓冲，frame_size 作废 */
            }
            if (elapsed_ms(&frame_start) > USB_RESPONDER_FRAME_STALE_MS) {
                fprintf(stderr, "rx: frame stuck at %zu/%zu bytes for >%dms, drop and resync\n",
                        rt->rx_size, frame_size, USB_RESPONDER_FRAME_STALE_MS);
                rt->rx_size = 0;
                break;
            }
        }
        if (rt->rx_resynced || rt->rx_size < frame_size) {
            continue; /* 半帧被丢，重新对帧 */
        }

        /* 5. decode（含 CRC 校验）→ 失败也是可恢复：丢掉这一帧、扫下一个 MAGIC 续读。
         * 长度字段自洽时下一个 MAGIC 恰在 frame_size 处，resync 会正确落位；即便是
         * 深度失步，也能扫到真正的下一帧头。 */
        raw = (uint8_t*)malloc(frame_size);
        if (!raw) {
            usb_responder_set_last_error("frame buffer oom");
            return false;
        }
        memcpy(raw, rt->rx_buf, frame_size);
        ok = usb_responder_protocol_decode_frame(raw, frame_size, out_frame);
        free(raw);
        if (!ok) {
            fprintf(stderr, "rx: frame decode/CRC failed (payload_len=%u), drop & resync\n",
                    payload_len);
            rx_resync_to_magic(rt);
            continue;
        }

        if (rt->rx_size > frame_size) {
            memmove(rt->rx_buf, rt->rx_buf + frame_size, rt->rx_size - frame_size);
        }
        rt->rx_size -= frame_size;
        log_frame_header(rt, "rx frame", &out_frame->header);
        return true;
    }
}

static bool send_kv_response(
    responder_runtime_t* rt, uint16_t type, uint32_t req_id, const usb_responder_kv_t* kvs, size_t count) {
    usb_responder_frame_t frame;
    uint8_t* payload = NULL;
    size_t payload_size = 0;
    bool ok = false;

    memset(&frame, 0, sizeof(frame));
    if (!usb_responder_protocol_encode_kv(kvs, count, &payload, &payload_size)) {
        return false;
    }
    frame.header.type = type;
    frame.header.request_id = req_id;
    frame.header.payload_len = (uint32_t)payload_size;
    frame.payload = payload;
    log_frame_header(rt, "tx frame begin", &frame.header);
    ok = usb_responder_protocol_write_frame(rt->ep_in_fd, &frame);
    if (ok) {
        log_frame_header(rt, "tx frame done", &frame.header);
    } else if (rt->cfg.verbose) {
        fprintf(stderr, "tx frame failed: %s\n", usb_responder_last_error());
    }
    free(payload);
    return ok;
}

static bool send_error(responder_runtime_t* rt, uint32_t req_id, const char* msg) {
    usb_responder_kv_t kv;
    kv.key = "message";
    kv.value = (char*)msg;
    return send_kv_response(rt, USB_RESPONDER_MSG_ERROR, req_id, &kv, 1);
}

#ifdef EPASS_OPERATOR_CATALOG
static bool send_operator_path(responder_runtime_t *rt, const usb_responder_frame_t *request) {
    size_t len = request->header.payload_len;
    char path[1916], result[1916];
    if (!len || len >= sizeof(path) || memchr(request->payload, 0, len))
        return send_error(rt, request->header.request_id, "invalid operator path");
    memcpy(path, request->payload, len);
    path[len] = 0;
    int err = epass_operator_query(request->header.type == USB_RESPONDER_MSG_PACKAGE_MANAGE ? 3 :
                                   request->header.type == USB_RESPONDER_MSG_OPERATOR_MANAGE ? 2 :
                                   request->header.type == USB_RESPONDER_MSG_OPERATOR_THUMBNAIL,
                                   path, result, sizeof(result));
    if (err) return send_error(rt, request->header.request_id, strerror(err));
    usb_responder_frame_t reply = {0};
    reply.header.type = request->header.type;
    reply.header.request_id = request->header.request_id;
    reply.header.payload_len = (uint32_t)strlen(result);
    reply.payload = (uint8_t *)result;
    return usb_responder_protocol_write_frame(rt->ep_in_fd, &reply);
}
#endif

static bool send_last_error(responder_runtime_t* rt, uint32_t req_id, const char* prefix) {
    char msg[512];
    const char* detail = usb_responder_last_error();
    if (detail && detail[0] != '\0') {
        snprintf(msg, sizeof(msg), "%s: %s", prefix, detail);
    } else {
        snprintf(msg, sizeof(msg), "%s", prefix);
    }
    return send_error(rt, req_id, msg);
}

static const char* kv_get(const usb_responder_kv_t* kvs, size_t count, const char* key) {
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(kvs[i].key, key) == 0) {
            return kvs[i].value;
        }
    }
    return NULL;
}

static bool handle_file_put_begin(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* path = NULL;
    const char* desire_storage = NULL;
    const char* perm = NULL;
    usb_responder_kv_t status[2];
    const bool checked = in->header.type == USB_RESPONDER_MSG_PUT_BEGIN_V2;
    uint64_t token = 0;
    char token_hex[17];

    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    path = kv_get(kvs, kv_count, "path");
    desire_storage = kv_get(kvs, kv_count, "desire_storage");
    perm = kv_get(kvs, kv_count, "perm");
    if (!path) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_error(rt, in->header.request_id, "missing path");
    }
    if (!usb_responder_file_begin_checked(&rt->files, in->header.request_id, path,
                                          desire_storage, perm, checked ? &token : NULL)) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_last_error(rt, in->header.request_id, "begin upload failed");
    }
    usb_responder_protocol_kv_free(kvs, kv_count);

    status[0].key = "status";
    status[0].value = "ok";
    status[1].key = "transfer_id";
    status[1].value = "request_id";
    if (checked) {
        snprintf(token_hex, sizeof(token_hex), "%016llx", (unsigned long long)token);
        status[1] = (usb_responder_kv_t){"token", token_hex};
    }
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, status, 2);
}

static bool handle_checked_upload(responder_runtime_t *rt, const usb_responder_frame_t *in) {
    uint32_t request = in->header.request_id;
    const uint8_t *p = in->payload;
    size_t len = in->header.payload_len;
    if (len < 12 || !read_le64(p + 4))
        return send_error(rt, request, "invalid upload token");
    uint32_t id = read_le32(p);
    uint64_t token = read_le64(p + 4);
    bool ok;
    if (in->header.type == USB_RESPONDER_MSG_PUT_CHUNK_V2 && len > 20) {
        ok = usb_responder_file_append_checked(&rt->files, id, token, read_le64(p + 12),
                                                p + 20, len - 20);
    } else if (in->header.type == USB_RESPONDER_MSG_PUT_END_V2 && len == 20 + SHA256_DIGEST_SIZE) {
        ok = usb_responder_file_finish_checked(&rt->files, id, token, read_le64(p + 12), p + 20);
    } else if (in->header.type == USB_RESPONDER_MSG_PUT_CANCEL_V2 && len == 12) {
        ok = usb_responder_file_cancel_checked(&rt->files, id, token);
    } else {
        return send_error(rt, request, "invalid upload payload");
    }
    if (!ok) return send_last_error(rt, request, "upload failed");
    usb_responder_kv_t status = {"status", "ok"};
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, request, &status, 1);
}

static bool handle_file_put_chunk(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    uint32_t transfer_id = in->header.request_id;
    const uint8_t* chunk = in->payload;
    size_t chunk_size = in->header.payload_len;
    usb_responder_kv_t status;

    if (chunk_size >= 4) {
        transfer_id = read_le32(chunk);
        chunk += 4;
        chunk_size -= 4;
    }
    if (!usb_responder_file_append_upload_chunk(&rt->files, transfer_id, chunk, chunk_size)) {
        return send_last_error(rt, in->header.request_id, "append upload failed");
    }
    status.key = "status";
    status.value = "ok";
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, &status, 1);
}

static bool handle_file_put_end(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    uint32_t transfer_id = in->header.request_id;
    usb_responder_kv_t status;
    if (in->header.payload_len >= 4) {
        transfer_id = read_le32(in->payload);
    }
    if (!usb_responder_file_finish_upload(&rt->files, transfer_id)) {
        return send_last_error(rt, in->header.request_id, "finish upload failed");
    }
    status.key = "status";
    status.value = "ok";
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, &status, 1);
}

static bool parse_u64_dec(const char* s, uint64_t* out) {
    char* end = NULL;
    unsigned long long v = 0;
    if (!s || *s == '\0') {
        return false;
    }
    errno = 0;
    v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0') {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

static bool handle_file_get(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* path = NULL;
    const char* offset_str = NULL;
    const char* length_str = NULL;
    FILE* fp = NULL;
    uint64_t file_size = 0;
    uint64_t offset = 0;
    uint64_t length = 0;
    uint64_t send_size = 0;
    uint64_t left = 0;
    bool ranged = false;
    uint8_t* buf = NULL;
    uint32_t crc_state = USB_RESPONDER_CRC32_INIT;
    usb_responder_frame_header_t hdr;
    bool ok = true;

    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    path = kv_get(kvs, kv_count, "path");
    offset_str = kv_get(kvs, kv_count, "offset");
    length_str = kv_get(kvs, kv_count, "length");
    if (!path) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_error(rt, in->header.request_id, "missing path");
    }
    if (offset_str) {
        if (!parse_u64_dec(offset_str, &offset)) {
            usb_responder_protocol_kv_free(kvs, kv_count);
            return send_error(rt, in->header.request_id, "invalid offset");
        }
        ranged = true;
    }
    if (length_str) {
        if (!parse_u64_dec(length_str, &length) || length > USB_RESPONDER_MAX_PAYLOAD) {
            usb_responder_protocol_kv_free(kvs, kv_count);
            return send_error(rt, in->header.request_id, "invalid length");
        }
        ranged = true;
    }
    if (!usb_responder_file_open_read(&rt->files, path, &fp, &file_size)) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_last_error(rt, in->header.request_id, "read file failed");
    }
    usb_responder_protocol_kv_free(kvs, kv_count);

    if (ranged) {
        /* 分段下载：[offset, offset+length) 与文件实际范围取交集。
         * offset 越界回空 payload 当 EOF；length 缺省取剩余（上限一帧）。 */
        uint64_t remain = offset < file_size ? file_size - offset : 0;
        send_size = length ? length : USB_RESPONDER_MAX_PAYLOAD;
        if (send_size > remain) {
            send_size = remain;
        }
    } else {
        /* 兼容旧主机的整文件单帧模式；大文件必须走分段 */
        if (file_size > USB_RESPONDER_MAX_PAYLOAD) {
            char msg[128];
            fclose(fp);
            snprintf(msg, sizeof(msg),
                     "file too large: %llu bytes (limit %u), use ranged FILE_GET (offset/length)",
                     (unsigned long long)file_size, USB_RESPONDER_MAX_PAYLOAD);
            return send_error(rt, in->header.request_id, msg);
        }
        send_size = file_size;
    }
    buf = (uint8_t*)malloc(USB_RESPONDER_IO_CHUNK);
    if (!buf) {
        fclose(fp);
        return send_error(rt, in->header.request_id, "oom");
    }
    if (send_size > 0 && fseeko(fp, (off_t)offset, SEEK_SET) != 0) {
        free(buf);
        fclose(fp);
        return send_error(rt, in->header.request_id, "seek failed");
    }

    /* 帧头先于 payload 发出而头里有整段 CRC，只能读两遍：第一遍只算 CRC，
     * 第二遍边读边发。内存峰值从 2×文件大小降到固定 16KB；第二遍基本命中
     * 页缓存，多花的时间相对 USB 传输可忽略。 */
    for (left = send_size; left > 0;) {
        size_t n = left > USB_RESPONDER_IO_CHUNK ? USB_RESPONDER_IO_CHUNK : (size_t)left;
        if (fread(buf, 1, n, fp) != n) {
            free(buf);
            fclose(fp);
            return send_error(rt, in->header.request_id, "read file failed");
        }
        crc_state = usb_responder_crc32_update(crc_state, buf, n);
        left -= n;
    }
    if (send_size > 0 && fseeko(fp, (off_t)offset, SEEK_SET) != 0) {
        free(buf);
        fclose(fp);
        return send_error(rt, in->header.request_id, "seek failed");
    }

    memset(&hdr, 0, sizeof(hdr));
    hdr.type = USB_RESPONDER_MSG_FILE_GET;
    hdr.request_id = in->header.request_id;
    hdr.payload_len = (uint32_t)send_size;
    log_frame_header(rt, "tx frame begin", &hdr);
    ok = usb_responder_protocol_write_header(rt->ep_in_fd,
                                             USB_RESPONDER_MSG_FILE_GET,
                                             in->header.request_id,
                                             (uint32_t)send_size,
                                             usb_responder_crc32_final(crc_state));
    /* 帧头一旦发出就承诺了 send_size 字节，之后必须把字节数补齐，否则下行流
     * 错位、整条连接报废。文件若在两遍之间被改小就补零凑数——CRC 对不上，
     * 主机按校验失败弃帧，但流仍对齐。 */
    for (left = send_size; ok && left > 0;) {
        size_t n = left > USB_RESPONDER_IO_CHUNK ? USB_RESPONDER_IO_CHUNK : (size_t)left;
        size_t got = fread(buf, 1, n, fp);
        if (got < n) {
            memset(buf + got, 0, n - got);
        }
        ok = usb_responder_write_full(rt->ep_in_fd, buf, n);
        left -= n;
    }
    free(buf);
    fclose(fp);
    if (!ok) {
        if (rt->cfg.verbose) {
            fprintf(stderr, "tx frame failed: %s\n", usb_responder_last_error());
        }
        return false;
    }
    log_frame_header(rt, "tx frame done", &hdr);
    return true;
}

static bool handle_file_list(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* path = NULL;
    char* file_list = NULL;
    char* dir_list = NULL;
    usb_responder_kv_t status[2];
    bool ok = false;

    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    path = kv_get(kvs, kv_count, "path");
    if (!path) {
        path = ".";
    }
    ok = usb_responder_file_list(&rt->files, path, &file_list, &dir_list);
    usb_responder_protocol_kv_free(kvs, kv_count);
    if (!ok) {
        free(file_list);
        free(dir_list);
        return send_last_error(rt, in->header.request_id, "list failed");
    }
    status[0].key = "files";
    status[0].value = file_list;
    status[1].key = "dirs";
    status[1].value = dir_list;
    ok = send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, status, 2);
    free(file_list);
    free(dir_list);
    return ok;
}

static bool handle_file_delete(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* path = NULL;
    const char* desire_storage = NULL;
    usb_responder_kv_t status;

    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    path = kv_get(kvs, kv_count, "path");
    desire_storage = kv_get(kvs, kv_count, "desire_storage");
    if (!path || !usb_responder_file_delete(&rt->files, path, desire_storage)) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_last_error(rt, in->header.request_id, "delete failed");
    }
    usb_responder_protocol_kv_free(kvs, kv_count);
    status.key = "status";
    status.value = "ok";
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, &status, 1);
}

static bool handle_file_rename(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* from = NULL;
    const char* to = NULL;
    const char* desire_storage = NULL;
    usb_responder_kv_t status;

    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    from = kv_get(kvs, kv_count, "from");
    to = kv_get(kvs, kv_count, "to");
    desire_storage = kv_get(kvs, kv_count, "desire_storage");
    if (!from || !to || !usb_responder_file_rename(&rt->files, from, to, desire_storage)) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_last_error(rt, in->header.request_id, "rename failed");
    }
    usb_responder_protocol_kv_free(kvs, kv_count);
    status.key = "status";
    status.value = "ok";
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, &status, 1);
}

static bool handle_file_mkdir(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* path = NULL;
    const char* parents_val = NULL;
    const char* desire_storage = NULL;
    bool parents = false;
    usb_responder_kv_t status;

    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    path = kv_get(kvs, kv_count, "path");
    parents_val = kv_get(kvs, kv_count, "parents");
    desire_storage = kv_get(kvs, kv_count, "desire_storage");
    if (parents_val != NULL &&
        (strcmp(parents_val, "1") == 0 || strcasecmp(parents_val, "true") == 0 ||
         strcasecmp(parents_val, "yes") == 0)) {
        parents = true;
    }
    if (!path || !usb_responder_dir_mkdir(&rt->files, path, parents, desire_storage)) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_last_error(rt, in->header.request_id, "mkdir failed");
    }
    usb_responder_protocol_kv_free(kvs, kv_count);
    status.key = "status";
    status.value = "ok";
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, &status, 1);
}

static bool handle_file_stat(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[USB_RESPONDER_MAX_KV] = {0};
    size_t kv_count = 0;
    const char* path = NULL;
    usb_responder_stat_info_t st;
    usb_responder_kv_t status[4];

    memset(&st, 0, sizeof(st));
    if (!usb_responder_protocol_decode_kv(in->payload, in->header.payload_len, kvs, USB_RESPONDER_MAX_KV, &kv_count)) {
        return send_error(rt, in->header.request_id, "invalid kv payload");
    }
    path = kv_get(kvs, kv_count, "path");
    if (!path || !usb_responder_file_stat(&rt->files, path, &st)) {
        usb_responder_protocol_kv_free(kvs, kv_count);
        return send_last_error(rt, in->header.request_id, "stat failed");
    }
    usb_responder_protocol_kv_free(kvs, kv_count);

    status[0].key = "owner";
    status[0].value = st.owner;
    status[1].key = "perm";
    status[1].value = st.perm;
    status[2].key = "size";
    status[2].value = st.size;
    status[3].key = "type";
    status[3].value = st.type;
    return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, status, 4);
}

/* 读取整个文本文件，返回 malloc 的缓冲；max_bytes 为最大允许大小。
 * 出错时 *out 留 NULL，返回 false。 */
static bool read_text_file(const char* path, size_t max_bytes, char** out) {
    FILE* f = NULL;
    char* buf = NULL;
    size_t cap = 1024;
    size_t used = 0;

    *out = NULL;
    f = fopen(path, "rb");
    if (!f) {
        return false;
    }
    buf = (char*)malloc(cap);
    if (!buf) {
        fclose(f);
        return false;
    }
    for (;;) {
        size_t want = 0;
        size_t got = 0;
        if (used + 1 >= cap) {
            size_t new_cap = cap * 2u;
            char* next = NULL;
            if (new_cap > max_bytes + 1) new_cap = max_bytes + 1;
            if (new_cap == cap) break;
            next = (char*)realloc(buf, new_cap);
            if (!next) {
                free(buf);
                fclose(f);
                return false;
            }
            buf = next;
            cap = new_cap;
        }
        want = cap - 1 - used;
        got = fread(buf + used, 1, want, f);
        used += got;
        if (got < want) break;
        if (used >= max_bytes) break;
    }
    fclose(f);
    /* /proc/device-tree/model 这类文件可能含 NUL；统一裁剪到首个 NUL，
     * 然后再 trim 末尾空白。 */
    {
        size_t i = 0;
        while (i < used && buf[i] != '\0') ++i;
        used = i;
    }
    while (used > 0 && (buf[used - 1] == '\n' || buf[used - 1] == '\r' ||
                        buf[used - 1] == ' ' || buf[used - 1] == '\t')) {
        --used;
    }
    buf[used] = '\0';
    *out = buf;
    return true;
}

/* 用我们已有的 shell exec 跑一条短命令，返回 trim 后的 stdout。
 * 失败或非零退出返回 false。 */
static bool exec_capture_trim(const char* cmdline, uint32_t timeout_ms, char** out) {
    usb_responder_shell_exec_options_t opt;
    usb_responder_shell_exec_result_t r;
    char* s = NULL;
    size_t n = 0;

    memset(&opt, 0, sizeof(opt));
    memset(&r, 0, sizeof(r));
    opt.timeout_ms = timeout_ms;
    opt.max_stdout = 4096;
    opt.max_stderr = 4096;

    *out = NULL;
    if (!usb_responder_exec_shell(cmdline, &opt, &r)) {
        return false;
    }
    if (r.timed_out || r.exit_code != 0) {
        usb_responder_shell_exec_result_free(&r);
        return false;
    }
    n = r.stdout_size;
    s = (char*)malloc(n + 1);
    if (!s) {
        usb_responder_shell_exec_result_free(&r);
        return false;
    }
    if (n > 0) memcpy(s, r.stdout_data, n);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t')) {
        --n;
    }
    s[n] = '\0';
    *out = s;
    usb_responder_shell_exec_result_free(&r);
    return true;
}

static bool handle_devinfo(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t kvs[11];
    char* model = NULL;
    char* rootfs = NULL;
    char* app = NULL;
    char* platform = NULL;
    char kernel_buf[128] = "";
    char sd_mounted_buf[2] = "0";
    char nand_total_buf[32] = "0";
    char nand_free_buf[32] = "0";
    char sd_total_buf[32] = "0";
    char sd_free_buf[32] = "0";
    struct utsname un = {0};
    usb_responder_storage_info_t storage;
    bool ok = false;

    memset(&kvs, 0, sizeof(kvs));

    if (!read_text_file("/proc/device-tree/model", 4096, &model)) {
        model = strdup("");
    }
    if (!read_text_file("/proc/device-tree/srgn,platform", 256, &platform)) {
        platform = strdup("");
    }
    if (uname(&un) == 0) {
        snprintf(kernel_buf, sizeof(kernel_buf), "%s", un.release);
    }
    if (!read_text_file("/etc/os-release", 8192, &rootfs)) {
        rootfs = strdup("");
    }
    if (!exec_capture_trim("/run/epass-packages/live/drm_app/app_720 version", 3000, &app)) {
        app = strdup("");
    }
    if (usb_responder_storage_info_read(&storage)) {
        snprintf(sd_mounted_buf, sizeof(sd_mounted_buf), "%u", storage.sd_mounted ? 1u : 0u);
        snprintf(nand_total_buf, sizeof(nand_total_buf), "%llu", (unsigned long long)storage.nand_total_bytes);
        snprintf(nand_free_buf, sizeof(nand_free_buf), "%llu", (unsigned long long)storage.nand_free_bytes);
        snprintf(sd_total_buf, sizeof(sd_total_buf), "%llu", (unsigned long long)storage.sd_total_bytes);
        snprintf(sd_free_buf, sizeof(sd_free_buf), "%llu", (unsigned long long)storage.sd_free_bytes);
    }

    kvs[0].key = "model";
    kvs[0].value = model ? model : (char*)"";
    kvs[1].key = "kernel";
    kvs[1].value = kernel_buf;
    kvs[2].key = "rootfs";
    kvs[2].value = rootfs ? rootfs : (char*)"";
    kvs[3].key = "app";
    kvs[3].value = app ? app : (char*)"";
    kvs[4].key = "sd_mounted";
    kvs[4].value = sd_mounted_buf;
    kvs[5].key = "nand_total_bytes";
    kvs[5].value = nand_total_buf;
    kvs[6].key = "nand_free_bytes";
    kvs[6].value = nand_free_buf;
    kvs[7].key = "sd_total_bytes";
    kvs[7].value = sd_total_buf;
    kvs[8].key = "sd_free_bytes";
    kvs[8].value = sd_free_buf;
    kvs[9].key = "platform";
    kvs[9].value = platform ? platform : (char*)"";
    kvs[10].key = "arch";
    kvs[10].value = un.machine;

    ok = send_kv_response(rt, USB_RESPONDER_MSG_DEVINFO, in->header.request_id, kvs, sizeof(kvs) / sizeof(kvs[0]));

    free(model);
    free(rootfs);
    free(app);
    free(platform);
    return ok;
}

static bool handle_command_exec(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_command_request_t req;
    usb_responder_shell_exec_options_t opt;
    usb_responder_shell_exec_result_t shell;
    usb_responder_command_result_t result;
    usb_responder_frame_t out;
    size_t payload_size = 0;
    bool ok = false;

    memset(&req, 0, sizeof(req));
    memset(&shell, 0, sizeof(shell));
    memset(&result, 0, sizeof(result));
    memset(&out, 0, sizeof(out));

    if (!usb_responder_protocol_decode_command_request(in->payload, in->header.payload_len, &req)) {
        return send_error(rt, in->header.request_id, "invalid command payload");
    }
    opt.timeout_ms = req.timeout_ms ? req.timeout_ms : rt->cfg.default_timeout_ms;
    opt.max_stdout = req.max_stdout ? req.max_stdout : rt->cfg.max_stdout;
    opt.max_stderr = req.max_stderr ? req.max_stderr : rt->cfg.max_stderr;

    bool executed = usb_responder_exec_shell(req.command, &opt, &shell);
    usb_responder_protocol_command_request_free(&req);
    if (rt->cfg.stop && *rt->cfg.stop) {
        usb_responder_shell_exec_result_free(&shell);
        return false;
    }
    if (!executed) return send_error(rt, in->header.request_id, "shell exec failed");

    result.exit_code = shell.exit_code;
    result.timed_out = shell.timed_out;
    result.duration_ms = shell.duration_ms;
    result.stdout_data = shell.stdout_data;
    result.stdout_size = shell.stdout_size;
    result.stderr_data = shell.stderr_data;
    result.stderr_size = shell.stderr_size;

    if (!usb_responder_protocol_encode_command_result(&result, &out.payload, &payload_size)) {
        usb_responder_shell_exec_result_free(&shell);
        return send_error(rt, in->header.request_id, "encode command result failed");
    }
    if (payload_size > UINT32_MAX) {
        free(out.payload);
        usb_responder_shell_exec_result_free(&shell);
        return send_error(rt, in->header.request_id, "command result too large");
    }
    out.header.type = USB_RESPONDER_MSG_COMMAND_RESULT;
    out.header.request_id = in->header.request_id;
    out.header.payload_len = (uint32_t)payload_size;
    log_frame_header(rt, "tx frame begin", &out.header);
    ok = usb_responder_protocol_write_frame(rt->ep_in_fd, &out);
    if (ok) {
        log_frame_header(rt, "tx frame done", &out.header);
    } else if (rt->cfg.verbose) {
        fprintf(stderr, "tx frame failed: %s\n", usb_responder_last_error());
    }

    free(out.payload);
    usb_responder_shell_exec_result_free(&shell);
    return ok;
}

static bool handle_frame(responder_runtime_t* rt, const usb_responder_frame_t* in) {
    usb_responder_kv_t hello[4];

    switch ((usb_responder_msg_type_t)in->header.type) {
    case USB_RESPONDER_MSG_HELLO:
        hello[0].key = "service";
        hello[0].value = "usb_responder";
        hello[1].key = "version";
        hello[1].value = "1";
        hello[2] = (usb_responder_kv_t){"file_put", "offset-sha256"};
        hello[3] = (usb_responder_kv_t){"file_commit", "conditional-v1"};
        return send_kv_response(rt, USB_RESPONDER_MSG_STATUS, in->header.request_id, hello, 4);
#ifdef EPASS_OPERATOR_CATALOG
    case USB_RESPONDER_MSG_OPERATOR_CATALOG:
    case USB_RESPONDER_MSG_OPERATOR_THUMBNAIL:
    case USB_RESPONDER_MSG_PACKAGE_MANAGE:
    case USB_RESPONDER_MSG_OPERATOR_MANAGE:
        return send_operator_path(rt, in);
#endif
    case USB_RESPONDER_MSG_PUT_BEGIN_V2:
    case USB_RESPONDER_MSG_FILE_PUT_BEGIN:
        return handle_file_put_begin(rt, in);
    case USB_RESPONDER_MSG_PUT_CHUNK_V2:
    case USB_RESPONDER_MSG_PUT_END_V2:
    case USB_RESPONDER_MSG_PUT_CANCEL_V2:
        return handle_checked_upload(rt, in);
    case USB_RESPONDER_MSG_FILE_PUT_CHUNK:
        return handle_file_put_chunk(rt, in);
    case USB_RESPONDER_MSG_FILE_PUT_END:
        return handle_file_put_end(rt, in);
    case USB_RESPONDER_MSG_FILE_GET:
        return handle_file_get(rt, in);
    case USB_RESPONDER_MSG_FILE_LIST:
        return handle_file_list(rt, in);
    case USB_RESPONDER_MSG_FILE_DELETE:
        return handle_file_delete(rt, in);
    case USB_RESPONDER_MSG_FILE_RENAME:
        return handle_file_rename(rt, in);
    case USB_RESPONDER_MSG_FILE_MKDIR:
        return handle_file_mkdir(rt, in);
    case USB_RESPONDER_MSG_FILE_STAT:
        return handle_file_stat(rt, in);
    case USB_RESPONDER_MSG_COMMAND_EXEC:
        return handle_command_exec(rt, in);
    case USB_RESPONDER_MSG_DEVINFO:
        return handle_devinfo(rt, in);
    default:
        return send_error(rt, in->header.request_id, "unsupported message type");
    }
}

static bool process_ep0_events(responder_runtime_t* rt, bool* enabled) {
    struct usb_functionfs_event events[4];
    ssize_t n = read(rt->ep0_fd, events, sizeof(events));
    size_t count = 0;

    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) {
            return true;
        }
        perror("read(ep0)");
        return false;
    }
    if (n % (ssize_t)sizeof(struct usb_functionfs_event) != 0) {
        if (rt->cfg.verbose) {
            fprintf(stderr, "invalid ep0 event size %zd\n", n);
        }
        return false;
    }
    count = (size_t)n / sizeof(struct usb_functionfs_event);
    for (size_t i = 0; i < count; ++i) {
        switch (events[i].type) {
        case FUNCTIONFS_BIND:
            if (rt->cfg.verbose) {
                fprintf(stderr, "ep0: BIND\n");
            }
            break;
        case FUNCTIONFS_ENABLE:
            if (rt->cfg.verbose) {
                fprintf(stderr, "ep0: ENABLE\n");
            }
            /* f_fs may replace an unread DISABLE with ENABLE. Keep the
             * re-enabled endpoints, but never carry over the old stream. */
            if (*enabled) {
                rt->rx_size = 0;
                rt->rx_resynced = true;
                usb_responder_file_abort_all_uploads(&rt->files);
            }
            *enabled = true;
            if (rt->cfg.on_event) rt->cfg.on_event(rt->cfg.event_ctx, USB_RESP_EVT_ENABLE);
            break;
        case FUNCTIONFS_DISABLE:
        case FUNCTIONFS_UNBIND:
            if (rt->cfg.verbose) {
                fprintf(stderr, "ep0: DISABLE/UNBIND\n");
            }
            *enabled = false;
            close_eps(rt);
            if (rt->cfg.on_event) rt->cfg.on_event(rt->cfg.event_ctx, USB_RESP_EVT_DISABLE);
            break;
        case FUNCTIONFS_SUSPEND:
            if (rt->cfg.on_event) rt->cfg.on_event(rt->cfg.event_ctx, USB_RESP_EVT_SUSPEND);
            break;
        case FUNCTIONFS_RESUME:
            if (rt->cfg.on_event) rt->cfg.on_event(rt->cfg.event_ctx, USB_RESP_EVT_RESUME);
            break;
        case FUNCTIONFS_SETUP:
            break;
        default:
            break;
        }
    }
    return true;
}

static bool handle_io_loop(responder_runtime_t* rt) {
    bool enabled = false;

    for (;;) {
        struct pollfd pfds[2];
        nfds_t n = 0;
        int pr = 0;

        if (rt->cfg.stop && *rt->cfg.stop) {
            break;
        }

        pfds[n].fd = rt->ep0_fd;
        pfds[n].events = POLLIN;
        n++;
        if (enabled && rt->ep_out_fd >= 0) {
            pfds[n].fd = rt->ep_out_fd;
            pfds[n].events = POLLIN;
            n++;
        }

        /* 有限超时：外部 stop 标志要能被看到（原版 -1 永久阻塞） */
        pr = poll(pfds, n, 500);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            return false;
        }
        if (pr == 0) {
            continue;
        }

        if (pfds[0].revents & POLLIN) {
            if (!process_ep0_events(rt, &enabled)) {
                return false;
            }
            if (enabled && rt->ep_in_fd < 0) {
                /* Unbinding aborts queued transfers but a later blocking
                 * read/write waits for the next ENABLE. The manager cannot
                 * rebind until this thread exits. O_NONBLOCK makes that
                 * disabled-endpoint case return EAGAIN; FunctionFS still
                 * waits synchronously for queued transfers to complete. */
                if (!open_ep(&rt->ep_in_fd, rt->cfg.ffs_mount, "ep1", O_RDWR | O_NONBLOCK) ||
                    !open_ep(&rt->ep_out_fd, rt->cfg.ffs_mount, "ep2", O_RDWR | O_NONBLOCK)) {
                    close_eps(rt);
                    enabled = false;
                }
            }
        }

        if (enabled && n > 1 && (pfds[1].revents & POLLIN)) {
            usb_responder_frame_t frame;
            memset(&frame, 0, sizeof(frame));
            if (!read_frame_buffered(rt, &frame)) {
                if (!rt->ep_shutdown && rt->cfg.verbose) {
                    fprintf(stderr, "read frame failed: %s\n", usb_responder_last_error());
                }
                close_eps(rt);
                enabled = false;
                continue;
            }
            log_frame_header(rt, "handle frame begin", &frame.header);
            if (!handle_frame(rt, &frame)) {
                if (rt->cfg.verbose) {
                    fprintf(stderr, "handle frame failed: %s\n", usb_responder_last_error());
                }
            }
            usb_responder_protocol_frame_free(&frame);
        } else if (enabled && n > 1 && (pfds[1].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            close_eps(rt);
            enabled = false;
        }
    }
    return true;
}

bool usb_responder_run(const usb_responder_config_t* config) {
    responder_runtime_t* rt;
    uint8_t* desc = NULL;
    size_t desc_size = 0;
    uint8_t* strings = NULL;
    size_t strings_size = 0;
    bool ok = false;
    bool signaled = false;

    if (!config || !config->ffs_mount) {
        return false;
    }
    /* rt 内嵌 files.sessions[16]（每个 2×4KB 路径），远超模块线程的
     * 64KB 栈——放栈上会直接踩穿守护页 SIGSEGV，必须上堆。 */
    rt = calloc(1, sizeof(*rt));
    if (!rt) {
        return false;
    }
    rt->cfg = *config;
    rt->ep0_fd = -1;
    rt->ep_in_fd = -1;
    rt->ep_out_fd = -1;
    if (rt->cfg.default_timeout_ms == 0) rt->cfg.default_timeout_ms = 8000;
    if (rt->cfg.max_stdout == 0) rt->cfg.max_stdout = 64 * 1024;
    if (rt->cfg.max_stderr == 0) rt->cfg.max_stderr = 64 * 1024;

    if (!usb_responder_file_ops_init(&rt->files)) {
        free(rt);
        return false;
    }
    if (!open_ep(&rt->ep0_fd, rt->cfg.ffs_mount, "ep0", O_RDWR)) {
        goto out;
    }
    if (!usb_responder_build_descriptors_blob(&desc, &desc_size) ||
        !usb_responder_build_strings_blob(&strings, &strings_size)) {
        goto out;
    }
    if (!usb_responder_write_full(rt->ep0_fd, desc, desc_size) ||
        !usb_responder_write_full(rt->ep0_fd, strings, strings_size)) {
        goto out;
    }

    /* 描述符+strings 已写入，functionfs 就绪，通知外部可以 bind UDC 了。
     * 缺这一步：调用方在描述符写完前 bind UDC 会得到 -19(ENODEV)。 */
    if (rt->cfg.on_ready) { rt->cfg.on_ready(rt->cfg.event_ctx); signaled = true; }

    ok = handle_io_loop(rt);

out:
    if (!signaled && rt->cfg.on_ready) rt->cfg.on_ready(rt->cfg.event_ctx);
    close_eps(rt);
    if (rt->ep0_fd >= 0) {
        close(rt->ep0_fd);
    }
    usb_responder_file_ops_shutdown(&rt->files);
    free(desc);
    free(strings);
    free(rt->rx_buf);
    free(rt);
    return ok;
}
