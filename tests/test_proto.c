/* Host unit tests for the wire parser/assembler (vectors from nc-flash-j2534
 * tests/test_readmsgs.c and live captures). Build: make test */
#include "../src/op2proto.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

static PASSTHRU_MSG out[16];
static int nout;
static void emit(void *ctx, const PASSTHRU_MSG *m) { (void)ctx; if (nout < 16) out[nout++] = *m; }

static op2_stream S;
static op2_asm A[10];

/* feed bytes, drain tokens; returns number of replies seen, last reply in *last */
static int feed(const void *b, size_t n, op2_token *last)
{
    op2_token t; int replies = 0;
    op2_stream_push(&S, b, n);
    while (op2_stream_next(&S, &t)) {
        if (t.kind == OP2_TOK_REPLY) { replies++; if (last) *last = t; }
        else op2_asm_record(&A[t.proto], &t, emit, NULL);
    }
    return replies;
}

static void reset(void) { op2_stream_init(&S); memset(A, 0, sizeof(A)); nout = 0; }

int main(void)
{
    op2_token r;

    /* live replies captured on COM3, firmware 1.17.4877 */
    reset();
    CHECK(feed("ari main code version : 1.17.4877\r\n", 35, &r) == 1);
    CHECK(r.type == 'i' && r.nargs == 0);
    CHECK(feed("arg6 1 500000 5\r\n", 17, &r) == 1);
    CHECK(r.type == 'g' && r.nargs == 4 && r.args[0] == 6 && r.args[2] == 500000 && r.args[3] == 5);
    CHECK(feed("arr 16 326 2\r\n", 14, &r) == 1 && r.args[1] == 326);
    CHECK(feed("are 9 12\r\n", 10, &r) == 1 && r.type == 'e' && r.args[0] == 9 && r.args[1] == 12);

    /* ISO15765 multi-record message: start, chunk, end */
    {
        static const unsigned char START[] = { 'a','r','6', 9, 0x80, 0,0,0,1, 0,0,0x07,0xE8 };
        static const unsigned char CHUNK[] = { 'a','r','6', 11, 0x00, 0,0,0,2, 0,0,0x07,0xE8, 0x76,0x01 };
        static const unsigned char END[]   = { 'a','r','6', 9, 0x40, 0,0,0,3, 0,0,0x07,0xE8 };
        reset();
        feed(START, sizeof START, NULL);
        CHECK(nout == 1 && out[0].RxStatus == START_OF_MESSAGE && out[0].DataSize == 4 && out[0].Data[3] == 0xE8);
        feed(CHUNK, sizeof CHUNK, NULL);
        CHECK(nout == 1);
        feed(END, sizeof END, NULL);
        CHECK(nout == 2 && out[1].RxStatus == 0 && out[1].DataSize == 6 && out[1].Data[4] == 0x76 && out[1].Data[5] == 0x01);
        CHECK(out[1].Timestamp == 3 && out[1].ProtocolID == ISO15765);
    }

    /* long message: CAN id repeated at the head of each chunk is kept once */
    {
        static const unsigned char C1[] = { 'a','r','6', 13, 0x00, 0,0,0,1, 0,0,0x07,0xE8, 0x49,0x02,0x01,0x57 };
        static const unsigned char C2[] = { 'a','r','6', 11, 0x00, 0,0,0,2, 0,0,0x07,0xE8, 0x46,0x31 };
        static const unsigned char E[]  = { 'a','r','6', 9, 0x40, 0,0,0,3, 0,0,0x07,0xE8 };
        reset();
        feed(C1, sizeof C1, NULL); feed(C2, sizeof C2, NULL); feed(E, sizeof E, NULL);
        CHECK(nout == 1 && out[0].DataSize == 10 && memcmp(out[0].Data + 4, "\x49\x02\x01\x57\x46\x31", 6) == 0);
    }

    /* byte-at-a-time delivery with interleaved aro/are must not misframe */
    {
        static const unsigned char MIX[] = { 'a','r','o',' ','4','\r','\n',
            'a','r','6', 11, 0x00, 0,0,0,2, 0,0,0x07,0xE8, 0x61,0x72,
            'a','r','e',' ','3','\r','\n',
            'a','r','6', 9, 0x40, 0,0,0,3, 0,0,0x07,0xE8 };
        size_t i; int replies = 0;
        reset();
        for (i = 0; i < sizeof MIX; i++) replies += feed(MIX + i, 1, NULL);
        CHECK(replies == 2);
        CHECK(nout == 1 && out[0].DataSize == 6 && out[0].Data[4] == 'a' && out[0].Data[5] == 'r');
    }

    /* raw CAN frame and loopback */
    {
        static const unsigned char F[]  = { 'a','r','5', 13, 0x00, 0,0,1,0, 0,0,0x07,0xE8, 1,2,3,4 };
        static const unsigned char LB[] = { 'a','r','5', 9, 0x20, 0,0,1,1, 0,0,0x07,0xDF };
        reset();
        feed(F, sizeof F, NULL); feed(LB, sizeof LB, NULL);
        CHECK(nout == 2 && out[0].ProtocolID == CAN && out[0].DataSize == 8 && out[0].Timestamp == 256);
        CHECK(out[1].RxStatus == TX_MSG_TYPE && out[1].DataSize == 4);   /* DLC 0 frame */
        /* loopback record with only an id still carries 4 bytes */
        reset();
        { static const unsigned char LB2[] = { 'a','r','5', 10, 0x20, 0,0,1,1, 0,0,0x07,0xDF, 9 };
          feed(LB2, sizeof LB2, NULL); }
        CHECK(nout == 1 && out[0].RxStatus == TX_MSG_TYPE && out[0].DataSize == 5);
    }

    /* ISO15765 TX done indication */
    {
        static const unsigned char TD[] = { 'a','r','6', 9, 0x10, 0,0,0,7, 0,0,0x07,0xE0 };
        reset();
        feed(TD, sizeof TD, NULL);
        CHECK(nout == 1 && out[0].RxStatus == TX_INDICATION && out[0].DataSize == 4);
    }

    /* K-line chunks without timestamp, end with timestamp */
    {
        static const unsigned char K1[] = { 'a','r','3', 3, 0x00, 0x11, 0x22 };
        static const unsigned char KE[] = { 'a','r','3', 5, 0x40, 0,0,0,4 };
        reset();
        feed(K1, sizeof K1, NULL); feed(KE, sizeof KE, NULL);
        CHECK(nout == 1 && out[0].ProtocolID == ISO9141 && out[0].DataSize == 2 && out[0].Timestamp == 4);
    }

    /* degenerate records: zero length, short, unknown type */
    {
        static const unsigned char Z[] = { 'a','r','6', 0, 'a','r','6', 2, 0x80, 0, 'a','r','6', 5, 0x77, 0,0,0,9,
                                           'a','r','o',' ','1','\r','\n' };
        reset();
        CHECK(feed(Z, sizeof Z, &r) == 1 && r.type == 'o');
        CHECK(nout == 1 && out[0].DataSize == 0);     /* the short start indication */
    }

    /* garbage before a reply is skipped */
    reset();
    CHECK(feed("\x00\xffxxaro 7\r\n", 11, &r) == 1 && r.args[0] == 7 && S.dropped == 4);

    printf(fails ? "%d FAILED\n" : "all tests passed\n", fails);
    return fails != 0;
}
