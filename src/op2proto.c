/* SPDX-License-Identifier: Apache-2.0
 * OpenPort 2.0 serial wire protocol.
 *
 * Stream grammar (libj2534_openport2 RE_NOTES, cross-checked against
 * nc-flash-j2534 ReadMsgs and live captures on firmware 1.17.4877):
 *   ASCII reply : 'a' 'r' <letter> ... "\r\n"     (aro/are/ari/arg/arf/arr/ary)
 *   binary rec. : 'a' 'r' <'1'..'9'> <len:u8> <ptype:u8> <len-1 bytes>
 *     CAN/ISO15765 data & indications: <ts:4 BE us> <CAN id:4 BE> <data...>
 *     K-line data chunk (ptype 0x00/0x20): raw bytes, no timestamp
 *     K-line end indication: <ts:4>
 * A third byte that is a digit means a binary record; a letter, an ASCII line.
 * Records are length-delimited, so payload bytes spelling "ar" never misframe.
 */
#include "op2proto.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

void op2_stream_init(op2_stream *s) { s->len = 0; s->dropped = 0; }

size_t op2_stream_push(op2_stream *s, const void *data, size_t n)
{
    size_t room = OP2_STREAM_CAP - s->len;
    if (n > room) n = room;
    memcpy(s->buf + s->len, data, n);
    s->len += n;
    return n;
}

static void consume(op2_stream *s, size_t n)
{
    if (n >= s->len) { s->len = 0; return; }
    memmove(s->buf, s->buf + n, s->len - n);
    s->len -= n;
}

void op2_parse_reply(const char *line, op2_token *t)
{
    const char *p = line;
    char *end;
    t->kind = OP2_TOK_REPLY;
    t->nargs = 0;
    t->type = 0;
    snprintf(t->text, sizeof(t->text), "%s", line);
    if (p[0] != 'a' || p[1] != 'r' || !p[2])
        return;
    t->type = p[2];
    p += 3;
    while (*p && t->nargs < 8) {
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') break;          /* "ari main code version..." */
        t->args[t->nargs++] = (uint32_t)strtoul(p, &end, 10);
        p = end;
    }
}

int op2_stream_next(op2_stream *s, op2_token *t)
{
    for (;;) {
        size_t i;
        if (s->len == 0) return OP2_TOK_NONE;
        /* resync on "ar" */
        if (s->buf[0] != 'a') {
            for (i = 1; i < s->len && s->buf[i] != 'a'; i++) ;
            s->dropped += i;
            consume(s, i);
            continue;
        }
        if (s->len < 3) return OP2_TOK_NONE;
        if (s->buf[1] != 'r') { s->dropped++; consume(s, 1); continue; }

        if (s->buf[2] >= '1' && s->buf[2] <= '9') {
            size_t L;
            if (s->len < 4) return OP2_TOK_NONE;
            L = s->buf[3];
            if (s->len < 4 + L) return OP2_TOK_NONE;
            memset(t, 0, sizeof(*t) - sizeof(t->rest));
            t->kind = OP2_TOK_RECORD;
            t->proto = (uint32_t)(s->buf[2] - '0');
            t->has_ptype = L >= 1;
            t->ptype = L >= 1 ? s->buf[4] : 0xFF;
            t->restlen = L >= 1 ? L - 1 : 0;
            if (t->restlen) memcpy(t->rest, s->buf + 5, t->restlen);
            consume(s, 4 + L);
            return OP2_TOK_RECORD;
        }

        /* ASCII line */
        for (i = 3; i < s->len && s->buf[i] != '\n'; i++) ;
        if (i >= s->len) {
            if (s->len > OP2_LINE_MAX) { s->dropped++; consume(s, 1); continue; }
            return OP2_TOK_NONE;
        }
        {
            char line[OP2_LINE_MAX];
            size_t n = i;                       /* exclude '\n' */
            while (n && s->buf[n - 1] == '\r') n--;
            if (n >= sizeof(line)) n = sizeof(line) - 1;
            memcpy(line, s->buf, n);
            line[n] = '\0';
            consume(s, i + 1);
            op2_parse_reply(line, t);
            return OP2_TOK_REPLY;
        }
    }
}

/* ------------------------------------------------------------ assembly */

static uint32_t be32(const unsigned char *b)
{
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}

void op2_asm_reset(op2_asm *a) { a->active = 0; a->loopback = 0; a->msg.DataSize = 0; }

static void append(PASSTHRU_MSG *m, const unsigned char *d, size_t n)
{
    if (m->DataSize + n > PM_DATA_LEN) n = PM_DATA_LEN - m->DataSize;
    memcpy(m->Data + m->DataSize, d, n);
    m->DataSize += (uint32_t)n;
}

/* CAN-family chunk: <ts:4><id:4><data>. The OpenPort repeats the CAN id at the
 * start of every chunk of a long ISO15765 message; keep it only once. */
static void append_can_chunk(op2_asm *a, const unsigned char *rest, size_t restlen)
{
    const unsigned char *c;
    size_t n;
    if (restlen <= 4) return;
    c = rest + 4; n = restlen - 4;
    if (a->msg.DataSize >= 4 && n >= 4 && memcmp(c, a->msg.Data, 4) == 0) { c += 4; n -= 4; }
    append(&a->msg, c, n);
}

static void emit_simple(uint32_t proto, uint32_t status, uint32_t ts, const unsigned char *d, size_t n,
                        op2_emit_fn emit, void *ctx)
{
    PASSTHRU_MSG m;
    memset(&m, 0, offsetof(PASSTHRU_MSG, Data));
    m.ProtocolID = proto;
    m.RxStatus = status;
    m.Timestamp = ts;
    if (n > PM_DATA_LEN) n = PM_DATA_LEN;
    memcpy(m.Data, d, n);
    m.DataSize = (uint32_t)n;
    m.ExtraDataIndex = (uint32_t)n;
    emit(ctx, &m);
}

void op2_asm_record(op2_asm *a, const op2_token *t, op2_emit_fn emit, void *ctx)
{
    const unsigned char *r = t->rest;
    size_t rl = t->restlen;
    uint32_t ts = rl >= 4 ? be32(r) : 0;
    int is_can = (t->proto == CAN || t->proto == ISO15765);

    if (!t->has_ptype) return;

    if (t->proto == CAN) {
        switch (t->ptype) {
        case OP2_PT_NORMAL:
        case OP2_PT_TX_LB:
            if (rl > 4)
                emit_simple(CAN, t->ptype == OP2_PT_TX_LB ? TX_MSG_TYPE : 0, ts, r + 4, rl - 4, emit, ctx);
            break;
        default:
            break;                          /* TX_DONE etc.: no CAN-level indication in 04.04 */
        }
        return;
    }

    switch (t->ptype) {
    case OP2_PT_RX_START:
    case OP2_PT_TX_LB_START:
        op2_asm_reset(a);
        a->active = 1;
        a->loopback = (t->ptype == OP2_PT_TX_LB_START);
        a->msg.ProtocolID = t->proto;
        a->msg.Timestamp = ts;
        /* First-frame indication: CAN id only (empty for K-line). */
        emit_simple(t->proto, START_OF_MESSAGE | (a->loopback ? TX_MSG_TYPE : 0), ts,
                    is_can && rl > 4 ? r + 4 : r, is_can && rl > 4 ? rl - 4 : 0, emit, ctx);
        break;

    case OP2_PT_NORMAL:
    case OP2_PT_TX_LB:
        if (!a->active) { op2_asm_reset(a); a->active = 1; a->msg.ProtocolID = t->proto; }
        if (t->ptype == OP2_PT_TX_LB) a->loopback = 1;
        if (is_can) append_can_chunk(a, r, rl);
        else append(&a->msg, r, rl);        /* K-line chunk: raw, no timestamp */
        break;

    case OP2_PT_RX_END:
    case OP2_PT_EXT_END:
    case OP2_PT_LB_END:
        if (is_can) append_can_chunk(a, r, rl);
        if (a->msg.DataSize || a->active) {
            uint32_t st = 0;
            if (t->ptype == OP2_PT_EXT_END) st |= ISO15765_ADDR_TYPE;
            if (t->ptype == OP2_PT_LB_END || a->loopback) st |= TX_MSG_TYPE;
            if (a->msg.DataSize)
                emit_simple(t->proto, st, ts, a->msg.Data, a->msg.DataSize, emit, ctx);
        }
        op2_asm_reset(a);
        break;

    case OP2_PT_TX_DONE:
        if (is_can && rl > 4)
            emit_simple(t->proto, TX_INDICATION, ts, r + 4, rl - 4, emit, ctx);
        break;

    default:
        break;
    }
}
