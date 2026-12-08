#ifndef FIDO_CBOR_H
#define FIDO_CBOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- 编码：写入定长缓冲，溢出置 err ---- */
typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t len;
    bool err;
} cbor_writer;

void cbor_w_init(cbor_writer *w, uint8_t *buf, size_t cap);
void cbor_w_uint(cbor_writer *w, uint64_t v);
void cbor_w_int(cbor_writer *w, int64_t v);
void cbor_w_bytes(cbor_writer *w, const uint8_t *data, size_t n);
void cbor_w_text(cbor_writer *w, const char *s);
void cbor_w_array(cbor_writer *w, size_t count);
void cbor_w_map(cbor_writer *w, size_t count);
void cbor_w_bool(cbor_writer *w, bool b);

/* ---- 解码：只读游标 ---- */
typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
} cbor_reader;

#define CBOR_TYPE_UINT 0
#define CBOR_TYPE_NEGINT 1
#define CBOR_TYPE_BYTES 2
#define CBOR_TYPE_TEXT 3
#define CBOR_TYPE_ARRAY 4
#define CBOR_TYPE_MAP 5
#define CBOR_TYPE_TAG 6
#define CBOR_TYPE_SIMPLE 7

void cbor_r_init(cbor_reader *r, const uint8_t *buf, size_t len);
/* peek 当前项的 major type，越界返回 -1 */
int cbor_r_peek_type(cbor_reader *r);
bool cbor_r_uint(cbor_reader *r, uint64_t *out);
bool cbor_r_int(cbor_reader *r, int64_t *out);
/* bytes/text 返回指向内部缓冲的指针（零拷贝） */
bool cbor_r_bytes(cbor_reader *r, const uint8_t **data, size_t *n);
bool cbor_r_text(cbor_reader *r, const uint8_t **data, size_t *n);
bool cbor_r_array(cbor_reader *r, size_t *count);
bool cbor_r_map(cbor_reader *r, size_t *count);
bool cbor_r_bool(cbor_reader *r, bool *out);
/* 跳过任意一个完整项（递归跳过容器） */
bool cbor_r_skip(cbor_reader *r);

#endif
