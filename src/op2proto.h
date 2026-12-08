/* SPDX-License-Identifier: Apache-2.0
 * OpenPort 2.0 serial wire protocol: stream tokenizer + message assembly.
 * Portable C (no OS calls) so it can be unit-tested on any host. */
#ifndef OP2_PROTO_H
#define OP2_PROTO_H
#include <stddef.h>
#include "j2534.h"

#define OP2_STREAM_CAP 65536
#define OP2_LINE_MAX   256

/* Received-record packet types (first byte after the length). */
#define OP2_PT_NORMAL      0x00
#define OP2_PT_TX_DONE     0x10
#define OP2_PT_TX_LB       0x20
#define OP2_PT_RX_END      0x40
#define OP2_PT_EXT_END     0x44
#define OP2_PT_LB_END      0x60
#define OP2_PT_RX_START    0x80
#define OP2_PT_TX_LB_START 0xA0

typedef struct {
    unsigned char buf[OP2_STREAM_CAP];
    size_t len;
    unsigned long dropped;          /* resync garbage bytes, for the log */
} op2_stream;

enum { OP2_TOK_NONE = 0, OP2_TOK_REPLY = 1, OP2_TOK_RECORD = 2 };

typedef struct {
    int kind;
    /* reply "ar<type> n n ... seq" */
    char type;
    uint32_t args[8];
    int nargs;
    char text[OP2_LINE_MAX];
    /* record 'a' 'r' <proto digit> <len> <ptype> <rest...> */
    uint32_t proto;
    unsigned char ptype;
    unsigned char rest[256];
    size_t restlen;                 /* len - 1 (bytes after ptype) */
    int has_ptype;                  /* len >= 1 */
} op2_token;

void op2_stream_init(op2_stream *s);
/* Append raw bytes; returns bytes accepted (drops if full). */
size_t op2_stream_push(op2_stream *s, const void *data, size_t n);
/* Extract one complete token; OP2_TOK_NONE if more bytes are needed. */
int op2_stream_next(op2_stream *s, op2_token *t);
void op2_parse_reply(const char *line, op2_token *t);

/* Per-channel assembly of multi-record messages (ISO15765, K-line). */
typedef struct {
    int active;
    int loopback;
    PASSTHRU_MSG msg;
} op2_asm;

typedef void (*op2_emit_fn)(void *ctx, const PASSTHRU_MSG *m);
/* Feed one record to the channel's assembler; emits 0..n J2534 messages. */
void op2_asm_record(op2_asm *a, const op2_token *t, op2_emit_fn emit, void *ctx);
void op2_asm_reset(op2_asm *a);

#endif
