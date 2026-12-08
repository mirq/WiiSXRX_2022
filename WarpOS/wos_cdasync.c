/*
 * wos_cdasync.c -- disc image reads that run while the emulator does.
 *
 * The 68k reads the image at about 1 MB/s, so a 64-sector run took ~160 ms
 * and the PPC stood still for all of it. Here a run is sent to the file
 * system as an ACTION_READ packet and the PPC goes on: while the game uses
 * one buffer, the next run is read into the other. The PPC only waits
 * (WaitPort) when the game asks for a sector that has not arrived yet.
 *
 * The handle is our own, so nothing else moves its file position.
 */
#include <string.h>

#include "wos_sys.h"
#include "wos_amiga.h"
#include "wos_cdasync.h"

#pragma pack(push, 2)
#include <dos/dosextens.h>
#pragma pack(pop)

#define RUN_SECTORS 64
/* A read the game waits for (a jump to a sector neither buffer holds):
 * this many sectors, and the rest of the run behind it as the read-ahead.
 * A whole run there stopped the PPC ~150 ms (XA music interleaved with game
 * data in Tekken 3's fights: 0.3-0.5 ms a frame on average). */
#define JUMP_SECTORS 4
/* The read-ahead after a jump doubles from there (4, 8, 16, 32), so each
 * run arrives before the game is through the one before it: a 64-sector
 * run straight after 8 sectors took the 68k ~150 ms while the game needed
 * its first sector ~50 ms later, and the PPC waited the rest (Tekken 3
 * fights: frames of 15-60 ms). In a steady stream every run has arrived
 * long before it is needed; what the PPC waits for is collecting it, the
 * 68k calls (GetMsg ~1 ms, WaitPort 2-5 ms with the message already in
 * the port), so the runs stay at READ_MAX and WaitPort is skipped when the
 * answer is in (arrived). SetEnv WSX_CDRUN n: the largest run. */
#define READ_MAX 32
static int s_read_max = -1;
#define SECTOR      2352
#define RUN_BYTES   (RUN_SECTORS * SECTOR)

static BPTR s_fh;
static struct FileHandle *s_fhp;
static struct MsgPort *s_reply;
static struct StandardPacket *s_pkt;
static unsigned char *s_buf[2];
static int s_first[2], s_count[2];  /* sectors held; count 0 = empty */
static int s_cur;                   /* the buffer being served */
static int s_pending = -1;          /* the buffer being filled, or -1 */
static int s_pend_first;
static int s_pend_len;              /* bytes asked for */
static int s_req[2];                /* sectors asked for, per buffer */
static uint32_t s_pos;              /* the file position after the last read */
static int s_ok;
static uint32_t s_send_tb;
/* [prof]: the age of a read when the game needed it (time-base ticks),
 * summed and the largest, for the waits */
uint32_t wos_cda_age_tb, wos_cda_age_max, wos_cda_lat_tb, wos_cda_lat_max;

static void send(LONG type, LONG a2, LONG a3)
{
    struct StandardPacket *p = s_pkt;
    memset(p, 0, sizeof(*p));
    p->sp_Msg.mn_Node.ln_Name = (char *)&p->sp_Pkt;
    p->sp_Msg.mn_ReplyPort = s_reply;
    p->sp_Pkt.dp_Link = &p->sp_Msg;
    p->sp_Pkt.dp_Port = s_reply;
    p->sp_Pkt.dp_Type = type;
    p->sp_Pkt.dp_Arg1 = s_fhp->fh_Arg1;
    p->sp_Pkt.dp_Arg2 = a2;
    p->sp_Pkt.dp_Arg3 = a3;
    p->sp_Pkt.dp_Res1 = 0x7ffffff1;     /* RES_PENDING */
    wos_cache_flush_data(p, sizeof(*p));
    PutMsg(s_fhp->fh_Type, &p->sp_Msg);
}

/* The 68k helper (cdhelper.s): it reads the image itself, so a read is a
 * request written into a control block and found done there, without the
 * two PPC->68k calls of a packet (PutMsg, GetMsg: 1-5 ms each, tens of ms
 * while the 68k is busy with the disk; Tekken 3 fights stalled a frame for
 * each read-ahead). Started with the image, stopped with it; when it cannot
 * start, the packets as before. SetEnv WSX_CDHELPER 0: the packets. */
#include "cdhelper.h"
enum { H_DOS, H_FH, H_REQ, H_POS, H_BUF, H_LEN, H_DONE, H_RES, H_QUIT, H_STATE, H_STACK, H_OLDSP, H_CHUNK, H_PAUSE, H_N };
#define HELPER_STACK 4096
static volatile uint32_t *s_hc;     /* the control block (PPC memory, as the packets) */
static void *s_hcode, *s_hstack;    /* the code and its stack (the Amiga's own memory) */
static uint32_t s_hseq;
static int s_helper;
static int s_pause;                 /* H_PAUSE as last written */
void wos_cda_pause(int on);
uint32_t wos_cda_helper_reads;

static uint32_t hc_get(int i)
{
    wos_cache_invalidate_data((void *)s_hc, H_N * 4);
    return s_hc[i];
}

static void hc_put(int i, uint32_t v)
{
    s_hc[i] = v;
    wos_cache_flush_data((void *)s_hc, H_N * 4);
}

/* waits up to ms for the helper's state; whether it came */
static int hc_wait_state(uint32_t state, int ms)
{
    uint64_t end = wos_now_us() + (uint64_t)ms * 1000;
    while (hc_get(H_STATE) != state) {
        if (wos_now_us() > end)
            return 0;
        wos_wait_until_us(wos_now_us() + 500);
    }
    return 1;
}

static void helper_free(void)
{
    if (s_hcode) FreeVec(s_hcode);
    if (s_hstack) FreeVec(s_hstack);
    if (s_hc) wos_free_ppc((void *)s_hc);
    s_hcode = s_hstack = NULL;
    s_hc = NULL;
}

static int helper_start(void)
{
    unsigned char code[sizeof wos_cdhelper];
    int i, at = -1;
    struct TagItem tags[5];

    if (!wos_env_int("WSX_CDHELPER", 1)) {
        wos_log("[cd] WSX_CDHELPER 0: DOS packets");
        return 0;
    }
    s_hc = wos_alloc_ppc(H_N * 4);
    /* Chip memory: the Amiga's own, and the only kind Sonnet's
     * powerpc.library does not turn into MEMF_PPC when the PPC asks exec
     * for memory (functionsppc.c, Run68K: AllocMem/AllocVec get MEMF_PPC
     * unless MEMF_CHIP). A 180-byte loop and its stack: chip speed does
     * not matter. */
    s_hstack = AllocVec(HELPER_STACK, MEMF_CHIP | MEMF_PUBLIC);
    s_hcode = AllocVec(sizeof wos_cdhelper, MEMF_CHIP | MEMF_PUBLIC);
    if (!s_hc || !s_hstack || !s_hcode) {
        wos_log("[cd] no memory for the 68k reader (%p %p %p): DOS packets", (void *)s_hc, s_hstack, s_hcode);
        helper_free();
        return 0;
    }
    memset((void *)s_hc, 0, H_N * 4);
    s_hc[H_DOS] = (uint32_t)DOSBase;
    s_hc[H_FH] = (uint32_t)s_fh;
    s_hc[H_STACK] = (uint32_t)s_hstack + HELPER_STACK;
    s_hc[H_CHUNK] = (uint32_t)wos_env_int("WSX_CDCHUNK", 4) * 2352;
    wos_cache_flush_data((void *)s_hc, H_N * 4);
    memcpy(code, wos_cdhelper, sizeof code);
    for (i = 0; i + 4 <= (int)sizeof code; i += 2)
        if (!memcmp(code + i, "CTL!", 4))
            at = i;
    if (at < 0) {
        wos_log("[cd] the 68k reader has no control slot: DOS packets");
        helper_free();
        return 0;
    }
    memcpy(code + at, (const void *)&s_hc, 4);
    wos_cache_flush_data(code, sizeof code);
    CopyMem(code, s_hcode, sizeof code);    /* the 68k copies it into its memory */
    CacheClearU();
    tags[0].ti_Tag = NP_Entry;      tags[0].ti_Data = (ULONG)s_hcode;
    tags[1].ti_Tag = NP_Name;       tags[1].ti_Data = (ULONG)"WiiStation CD reader";
    tags[2].ti_Tag = NP_StackSize;  tags[2].ti_Data = 2048;
    tags[3].ti_Tag = NP_Priority;   tags[3].ti_Data = 0;    /* below MiniGL's polling host (-1) it starved */
    tags[4].ti_Tag = TAG_END;       tags[4].ti_Data = 0;
    if (!CreateNewProc(tags)) {
        wos_log("[cd] CreateNewProc failed: DOS packets");
        helper_free();
        return 0;
    }
    if (!hc_wait_state(1, 2000)) {
        /* not running, or not yet: leave its memory alone, use the packets */
        wos_log("[cd] the 68k reader did not start: DOS packets");
        s_hcode = s_hstack = NULL;
        s_hc = NULL;
        return 0;
    }
    s_hseq = 0;
    s_pause = 0;
    wos_log("[cd] image read by the 68k reader (no PPC->68k call a read), %lu bytes a Read",
            (unsigned long)s_hc[H_CHUNK]);
    return 1;
}

static void helper_stop(void)
{
    if (!s_helper)
        return;
    s_helper = 0;
    hc_put(H_QUIT, 1);
    if (!hc_wait_state(2, 3000)) {
        wos_log("[cd] the 68k reader did not stop: its memory is left");
        s_hcode = s_hstack = NULL;
        s_hc = NULL;
        return;
    }
    helper_free();
}

/* Whether the packet in flight has been answered, without a 68k call: the
 * file system sets dp_Res1 (sent as RES_PENDING) before it replies. Only
 * our own packet is read: a cache operation on the 68k's reply port
 * (exec memory) hangs this machine. */
#define RES_PENDING 0x7ffffff1
static int arrived(void)
{
    if (s_helper)
        return hc_get(H_DONE) == s_hseq;
    wos_cache_invalidate_data(s_pkt, sizeof(*s_pkt));
    return s_pkt->sp_Pkt.dp_Res1 != RES_PENDING;
}

uint32_t wos_cda_arrived, wos_cda_arrived_tb;

/* Wait for the one packet in flight; its dp_Res1. */
uint32_t wos_cda_t_wait, wos_cda_t_get, wos_cda_t_inv;
static LONG reply(void)
{
    uint32_t t0 = wos_tb_lo(), t1, t2;
    if (s_helper) {
        int paused = s_pause;
        wos_cda_pause(0);               /* the PPC waits for this read: full speed */
        while (!arrived())
            wos_wait_until_us(wos_now_us() + 200);
        wos_cda_t_wait += wos_tb_lo() - t0;
        wos_cda_pause(paused);
        return (LONG)hc_get(H_RES);
    }
    /* answered already (dp_Res1 set): GetMsg takes it without a WaitPort,
     * a 68k call of 2-5 ms here even with the message in the port */
    if (!arrived())
        WaitPort(s_reply);
    t1 = wos_tb_lo();
    GetMsg(s_reply);
    t2 = wos_tb_lo();
    wos_cache_invalidate_data(s_pkt, sizeof(*s_pkt));
    wos_cda_t_wait += t1 - t0;
    wos_cda_t_get += t2 - t1;
    return s_pkt->sp_Pkt.dp_Res1;
}

/* Starts reading RUN_SECTORS from sector into buffer b; the file is
 * positioned there first if it is not already. */
static int start_read_n(int b, int sector, int n)
{
    uint32_t at = (uint32_t)sector * SECTOR;
    if (s_helper) {     /* a request: the helper seeks when it must */
        s_count[b] = 0;
        wos_cache_flush_data(s_buf[b], (uint32_t)n * SECTOR);
        s_hc[H_POS] = at;
        s_hc[H_BUF] = (uint32_t)s_buf[b];
        s_hc[H_LEN] = (uint32_t)n * SECTOR;
        wos_cache_flush_data((void *)s_hc, H_N * 4);
        hc_put(H_REQ, ++s_hseq);        /* last: the helper reads the rest first */
        s_pos = at;
        s_send_tb = wos_tb_lo();
        s_pending = b;
        s_pend_first = sector;
        s_pend_len = n * SECTOR;
        s_req[b] = n;
        wos_prof_reads += 0x100;
        wos_cda_helper_reads++;
        return 0;
    }
    if (at != s_pos) {
        send(ACTION_SEEK, (LONG)at, OFFSET_BEGINNING);
        if (reply() < 0)
            return -1;
        s_pos = at;
    }
    s_count[b] = 0;
    wos_cache_flush_data(s_buf[b], (uint32_t)n * SECTOR);
    send(ACTION_READ, (LONG)s_buf[b], (LONG)n * SECTOR);
    s_send_tb = wos_tb_lo();
    s_pending = b;
    s_pend_first = sector;
    s_pend_len = n * SECTOR;
    s_req[b] = n;
    wos_prof_reads += 0x100;        /* read-ahead fills, bits 8-15 */
    return 0;
}

static int start_read(int b, int sector, int n)
{
    if (s_read_max < 0) {
        s_read_max = wos_env_int("WSX_CDRUN", READ_MAX);
        if (s_read_max < JUMP_SECTORS) s_read_max = JUMP_SECTORS;
        if (s_read_max > RUN_SECTORS) s_read_max = RUN_SECTORS;
    }
    if (n > s_read_max)
        n = s_read_max;
    return start_read_n(b, sector, n);
}

static void finish_read(void)
{
    int b = s_pending;
    LONG n;
    if (b < 0)
        return;
    n = reply();
    s_pending = -1;
    {
        uint32_t t0 = wos_tb_lo();
        wos_cache_invalidate_data(s_buf[b], (uint32_t)s_pend_len);
        wos_cda_t_inv += wos_tb_lo() - t0;
    }
    if (n < 0)
        n = 0;
    s_pos += (uint32_t)n;
    if (n < s_pend_len)             /* the end of the file, or an error */
        s_pos = 0xffffffffu;        /* seek before the next read */
    s_first[b] = s_pend_first;
    s_count[b] = (int)n / SECTOR;
}

static int holds(int b, int sector)
{
    return s_count[b] && sector >= s_first[b] && sector < s_first[b] + s_count[b];
}

int wos_cda_open(const char *path)
{
    wos_cda_close();
    s_fh = Open((STRPTR)path, MODE_OLDFILE);
    if (!s_fh)
        return 0;
    s_fhp = (struct FileHandle *)BADDR(s_fh);
    if (!s_fhp->fh_Type)            /* NIL: and the like have no handler */
        goto fail;
    s_reply = CreateMsgPort();
    s_pkt = wos_alloc_ppc(sizeof(*s_pkt));
    s_buf[0] = wos_alloc_ppc(RUN_BYTES);
    s_buf[1] = wos_alloc_ppc(RUN_BYTES);
    if (!s_reply || !s_pkt || !s_buf[0] || !s_buf[1])
        goto fail;
    s_pos = 0;
    s_count[0] = s_count[1] = 0;
    s_cur = 0;
    s_pending = -1;
    s_helper = helper_start();
    s_ok = 1;
    return 1;
fail:
    wos_cda_close();
    return 0;
}

void wos_cda_close(void)
{
    if (s_pending >= 0)
        finish_read();
    helper_stop();      /* before the buffers and the handle go */
    s_ok = 0;
    if (s_buf[0]) wos_free_ppc(s_buf[0]);
    if (s_buf[1]) wos_free_ppc(s_buf[1]);
    if (s_pkt) wos_free_ppc(s_pkt);
    if (s_reply) DeleteMsgPort(s_reply);
    if (s_fh) Close(s_fh);
    s_buf[0] = s_buf[1] = NULL;
    s_pkt = NULL;
    s_reply = NULL;
    s_fh = 0;
    s_fhp = NULL;
}

int wos_cda_ok(void)
{
    return s_ok;
}

/* While the PPC waits in a texture upload for MiniGL's host, the 68k
 * reader sleeps between pieces of a read: the host polls at priority -1
 * and gets no 68k time while a read runs (uploads took 40-60 ms). Paused
 * for the PPC's whole drawing time (GPU DMA, present) or whole busy frame
 * instead, the reads fell behind: more slow frames, fights 59.5 / 55 fps. */
void wos_cda_pause(int on)
{
    if (s_helper && s_pause != on) {
        s_pause = on;
        hc_put(H_PAUSE, (uint32_t)on);
    }
}

int wos_cda_busy(void)                  /* the 68k still reading */
{
    return s_pending >= 0 && !arrived();
}

/* [prof]: jumps (sectors neither buffer held), waits for the run in flight,
 * and the time-base ticks of each */
uint32_t wos_cda_jumps, wos_cda_waits, wos_cda_jump_tb, wos_cda_wait_tb;

int wos_cda_read(int sector, void *dest)
{
    int other;
    if (!s_ok || sector < 0)
        return -1;
    if (!holds(s_cur, sector)) {
        uint32_t t0 = wos_tb_lo();
        if (s_pending >= 0) {
            uint32_t age = t0 - s_send_tb, lat;
            if (arrived()) {    /* already there: only the 68k calls */
                uint32_t t2 = wos_tb_lo();
                finish_read();
                wos_cda_arrived++;
                wos_cda_arrived_tb += wos_tb_lo() - t2;
                goto got;
            }
            finish_read();
            lat = wos_tb_lo() - s_send_tb;
            wos_cda_waits++;
            wos_cda_wait_tb += wos_tb_lo() - t0;
            wos_cda_age_tb += age;
            wos_cda_lat_tb += lat;
            if (age > wos_cda_age_max) wos_cda_age_max = age;
            if (lat > wos_cda_lat_max) wos_cda_lat_max = lat;
        }
got:
        if (holds(s_cur ^ 1, sector))
            s_cur ^= 1;
        else {
            uint32_t t1 = wos_tb_lo();
            wos_cda_jumps++;
            if (start_read_n(s_cur, sector, JUMP_SECTORS) < 0)
                return -1;
            finish_read();
            wos_cda_jump_tb += wos_tb_lo() - t1;
            if (!holds(s_cur, sector))
                return -1;
        }
    }
    memcpy(dest, s_buf[s_cur] + (sector - s_first[s_cur]) * SECTOR, SECTOR);

    /* Keep the next run coming while this one is used. */
    other = s_cur ^ 1;
    if (s_pending < 0 && s_pos != 0xffffffffu) {
        int next = s_first[s_cur] + s_count[s_cur];
        if (s_count[s_cur] && s_count[s_cur] == s_req[s_cur] && !holds(other, next))
            start_read(other, next, s_req[s_cur] * 2);
    }
    return SECTOR;
}
