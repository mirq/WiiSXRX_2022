/*
 * wos_input.c -- the PSX pads from the Amiga's keyboard and joystick ports.
 *
 * Keyboard: IDCMP_RAWKEY from the display's window, raw Amiga scancodes with
 * bit 7 (IECODE_UP_PREFIX) on release. The port is drained every frame, as
 * quake3amiga does: its signal bit belongs to the task that opened the
 * window, which is MiniGL's 68k host, so SetSignal here never shows it.
 * CTRL-C still comes as a signal. Joysticks and CD32 pads: lowlevel.library ReadJoyPort. Each read is
 * a trip to the 68k, so a port is read every frame only while something
 * answers in it; an empty one is looked at again about once a second.
 *
 * USB XInput pads: xinput.class's public status block, read from memory.
 *
 * PSX pad 1 is the keyboard, joystick port 1 and USB pad 1; pad 2 is joystick
 * port 0 (the mouse port) and USB pad 2, present while either answers.
 */
#include <string.h>

#include "wos_input.h"
#include "wos_sys.h"
#include "wos_amiga.h"
#include "../Gamecube/wiiSXconfig.h"

#define AKEY_ESC      0x45
#define AKEY_F5       0x54
#define AKEY_F7       0x56
#define AKEY_F10      0x59
#define AKEY_F8       0x57
#define AKEY_F9       0x58
#define AKEY_UP_PREFIX 0x80

/* The keyboard's PSX bindings: raw key -> PSXB_* bit. */
static uint16_t s_keymap[128];
static uint8_t  s_keydown[128];
/* Frames a pressed key still reads as held after its release: the port is
 * drained every few frames, and a tap can come and go inside one drain. */
#define KEY_LATCH 4
static uint8_t  s_keylatch[128];
static unsigned s_peek_drains, s_timer_drains, s_timer_mail, s_peek_empty;
static uint32_t s_t_sig, s_t_drain, s_t_peek;    /* time-base ticks, for the log */

/* Joystick ports: live (a stick or pad answers) and when to look again. */
static int      s_port_live[2];
static int      s_port_probe[2];
static uint16_t s_port_buttons[2];     /* active HIGH while held */

static void set_default_keys(void)
{
    memset(s_keymap, 0, sizeof(s_keymap));
    s_keymap[0x4C] = PSXB_UP;
    s_keymap[0x4D] = PSXB_DOWN;
    s_keymap[0x4E] = PSXB_RIGHT;
    s_keymap[0x4F] = PSXB_LEFT;
    s_keymap[0x32] = PSXB_CROSS;      /* X */
    s_keymap[0x33] = PSXB_CIRCLE;     /* C */
    s_keymap[0x31] = PSXB_SQUARE;     /* Z */
    s_keymap[0x21] = PSXB_TRIANGLE;   /* S */
    s_keymap[0x10] = PSXB_L1;         /* Q */
    s_keymap[0x11] = PSXB_R1;         /* W */
    s_keymap[0x01] = PSXB_L2;         /* 1 */
    s_keymap[0x02] = PSXB_R2;         /* 2 */
    s_keymap[0x44] = PSXB_START;      /* RETURN */
    s_keymap[0x43] = PSXB_START;      /* ENTER */
    s_keymap[0x40] = PSXB_SELECT;     /* SPACE */
}

/* Off by default, as quake3amiga's in_joystick: a ReadJoyPort is a 68k trip of
 * about 5 ms on the A4000. SetEnv WSX_JOYPORTS 1 reads one port a frame. */
static int s_joyports;

/* USB XInput pads through xinput.class (Aminet driver/input/XInputClassic).
 * The class keeps each pad's last report in a public block (semaphore
 * "XInputClassic.1.status", its shared.h), read here straight from memory:
 * no 68k trip a frame. Byte offsets of its 68k layout (2-byte aligned),
 * read bytewise because the slots are not 4-byte aligned. */
#define XI_MAGIC        0x58494331UL
#define XI_OFF_MAGIC    0x2E
#define XI_OFF_VERSION  0x32
#define XI_OFF_SLOTS    0x4E
#define XI_SLOT_SIZE    0x88
#define XI_OFF_STAGE    0x00    /* ULONG; XI_ACTIVE = 3 */
#define XI_OFF_REPORT   0x3C    /* UWORD buttons, UBYTE lt, rt, WORD lx, ly, rx, ry */
static const volatile uint8_t *s_xi;

static uint32_t xi_u32(const volatile uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* An axis (-32768..32767) as a PSX stick byte, 128 the centre. */
static uint8_t xi_axis(const volatile uint8_t *p, int invert)
{
    int v = (int8_t)p[0];               /* the high byte is enough */
    return (uint8_t)(invert ? 127 - v : v + 128);
}

static void xi_find(void)
{
    struct SignalSemaphore *sem;
    const volatile uint8_t *b;

    if (!wos_env_int("WSX_XINPUT", 1))
        return;
    Forbid();
    sem = FindSemaphore((STRPTR)"XInputClassic.1.status");
    Permit();
    if (!sem) {
        wos_log("[input] no xinput.class: USB XInput pads off");
        return;
    }
    b = (const volatile uint8_t *)sem;
    if (xi_u32(b + XI_OFF_MAGIC) != XI_MAGIC || xi_u32(b + XI_OFF_VERSION) != 1) {
        wos_log("[input] xinput.class block %08lx: unknown magic/version, pads off",
                (unsigned long)sem);
        return;
    }
    s_xi = b;
    wos_log("[input] xinput.class found: USB pads 1 and 2 are PSX pads 1 and 2");
}

/* PSX buttons held on xinput.class's pad `slot` (0 or 1), 0 when none is
 * there; its sticks into st. */
static uint16_t xi_pad(int slot, WosPadState *st, int *active)
{
    /* XInput button bits 0..15 -> PSX: d-pad, Start, Back, sticks, LB, RB,
     * Guide, -, A, B, X, Y. */
    static const uint16_t map[16] = {
        PSXB_UP, PSXB_DOWN, PSXB_LEFT, PSXB_RIGHT, PSXB_START, PSXB_SELECT,
        PSXB_L3, PSXB_R3, PSXB_L1, PSXB_R1, 0, 0,
        PSXB_CROSS, PSXB_CIRCLE, PSXB_SQUARE, PSXB_TRIANGLE
    };
    const volatile uint8_t *s, *r;
    uint16_t xb, b = 0;
    int i;

    *active = 0;
    /* The class may have been removed since: its block then fails the magic. */
    if (!s_xi || xi_u32(s_xi + XI_OFF_MAGIC) != XI_MAGIC)
        return 0;
    s = s_xi + XI_OFF_SLOTS + slot * XI_SLOT_SIZE;
    if (xi_u32(s + XI_OFF_STAGE) != 3)
        return 0;
    *active = 1;
    r = s + XI_OFF_REPORT;
    xb = (uint16_t)((r[0] << 8) | r[1]);
    for (i = 0; i < 16; i++)
        if (xb & (1u << i))
            b |= map[i];
    if (r[2] > 127) b |= PSXB_L2;
    if (r[3] > 127) b |= PSXB_R2;
    st->lx = xi_axis(r + 4, 0);
    st->ly = xi_axis(r + 6, 1);
    st->rx = xi_axis(r + 8, 0);
    st->ry = xi_axis(r + 10, 1);
    /* A digital PSX pad has no sticks: the left one works the d-pad. */
    if (controllerType != CONTROLLERTYPE_ANALOG) {
        if (st->lx < 64)  b |= PSXB_LEFT;
        if (st->lx > 192) b |= PSXB_RIGHT;
        if (st->ly < 64)  b |= PSXB_UP;
        if (st->ly > 192) b |= PSXB_DOWN;
    }
    return b;
}

void wos_input_init(void)
{
    s_joyports = wos_env_int("WSX_JOYPORTS", 0);
    xi_find();
    set_default_keys();
    memset(s_keydown, 0, sizeof(s_keydown));
    memset(s_keylatch, 0, sizeof(s_keylatch));
    memset(s_port_live, 0, sizeof(s_port_live));
    memset(s_port_probe, 0, sizeof(s_port_probe));
    memset(s_port_buttons, 0, sizeof(s_port_buttons));
}

void wos_input_shutdown(void)
{
}

void wos_input_bind_key(uint16_t psx_button, int rawkey)
{
    int i;
    if (rawkey < 0 || rawkey > 127)
        return;
    for (i = 0; i < 128; i++)
        if (s_keymap[i] == psx_button)
            s_keymap[i] = 0;
    s_keymap[rawkey] = psx_button;
}

static uint16_t keyboard_buttons(void)
{
    uint16_t b = 0;
    int i;
    for (i = 0; i < 128; i++)
        if (s_keydown[i] || s_keylatch[i])
            b |= s_keymap[i];
    return b;
}

int wos_pcprof_key;
static unsigned handle_key(UWORD code, UWORD qual)
{
    int down = !(code & AKEY_UP_PREFIX);
    int key  = code & 0x7F;

    s_keydown[key] = (uint8_t)down;
    if (down)
        s_keylatch[key] = KEY_LATCH;
    if (!down || (qual & IEQUALIFIER_REPEAT))
        return 0;
    switch (key) {
    case AKEY_ESC: return WOS_ACT_QUIT;
    case AKEY_F5:  return WOS_ACT_SAVESTATE;
    case AKEY_F7:  return WOS_ACT_LOADSTATE;
    case AKEY_F10: return WOS_ACT_FASTFWD;
    case AKEY_F9: {     /* diagnosis: the PC sampler (WSX_PMC 1 + WSX_PMCPROF) starts now */
        extern int wos_pcprof_key;
        wos_pcprof_key = 1;
        return 0;
    }
    case AKEY_F8: {     /* diagnosis: the next present into T:shot.ppm, the
                         * frame after next's primitives into the log */
        extern int wos_shot_req, wos_probe_frame, framesdone;
        wos_shot_req = 1;
        wos_probe_frame = framesdone + 2;
        return 0;
    }
    }
    return 0;
}

static void read_port(ULONG port, int slot)
{
    ULONG s, type;
    uint16_t b = 0;
    uint64_t t0;
    uint32_t us;

    if (!LowLevelBase)
        return;
    if (!s_port_live[slot] && s_port_probe[slot]-- > 0)
        return;
    s_port_probe[slot] = 60;

    t0 = wos_now_us();
    s = ReadJoyPort(port);
    us = (uint32_t)(wos_now_us() - t0);
    if (us > 3000)
        wos_log("[joy] ReadJoyPort(%lu) took %lu us", (unsigned long)port, (unsigned long)us);

    type = s & JP_TYPE_MASK;
    s_port_live[slot] = (type == JP_TYPE_JOYSTK || type == JP_TYPE_GAMECTLR);
    if (!s_port_live[slot]) {
        s_port_buttons[slot] = 0;
        return;
    }
    if (s & JPF_JOY_UP)    b |= PSXB_UP;
    if (s & JPF_JOY_DOWN)  b |= PSXB_DOWN;
    if (s & JPF_JOY_LEFT)  b |= PSXB_LEFT;
    if (s & JPF_JOY_RIGHT) b |= PSXB_RIGHT;
    if (s & JPF_BUTTON_RED)  b |= PSXB_CROSS;
    if (s & JPF_BUTTON_BLUE) b |= PSXB_CIRCLE;
    if (type == JP_TYPE_GAMECTLR) {
        if (s & JPF_BUTTON_GREEN)   b |= PSXB_SQUARE;
        if (s & JPF_BUTTON_YELLOW)  b |= PSXB_TRIANGLE;
        if (s & JPF_BUTTON_REVERSE) b |= PSXB_L1;
        if (s & JPF_BUTTON_FORWARD) b |= PSXB_R1;
        if (s & JPF_BUTTON_PLAY)    b |= PSXB_START;
        /* No SELECT on a CD32 pad: both shoulders with PLAY give it. */
        if ((b & (PSXB_L1 | PSXB_R1 | PSXB_START)) == (PSXB_L1 | PSXB_R1 | PSXB_START))
            b = (b & ~(PSXB_L1 | PSXB_R1 | PSXB_START)) | PSXB_SELECT;
    }
    s_port_buttons[slot] = b;
}

/* Whether a message waits at the port, read from the PPC without a trip to
 * the 68k: an empty Exec list's head points at its own tail node. The 68k
 * (Intuition) writes the list, so the PPC may see it late; the caller also
 * drains the port every few frames regardless. */
static int port_has_message(struct MsgPort *port)
{
    volatile struct List *l = &port->mp_MsgList;
    return l->lh_Head != (struct Node *)&l->lh_Tail;
}

unsigned wos_input_poll(void *window)
{
    struct Window *win = (struct Window *)window;
    static unsigned frame;
    unsigned act = 0;

    /* Each OS call is a 68k trip (~2.5 ms for these two): the signals are
     * looked at once a second, the window's port only when it has mail. */
    /* Each 68k call is several ms on this machine (SetSignal: 12-72 ms per
     * 300 frames at one call every 50): CTRL-C every 300 frames, the
     * port's safety drain every 150. */
    if (++frame % 300 == 0) {
        uint32_t t0 = wos_tb_lo();
        ULONG sigs = SetSignal(0, 0);
        s_t_sig += wos_tb_lo() - t0;
        if (sigs & SIGBREAKF_CTRL_C) {
            SetSignal(0, SIGBREAKF_CTRL_C);
            act |= WOS_ACT_QUIT;
        }
    }
    {
        int i;
        for (i = 0; i < 128; i++)
            if (s_keylatch[i])
                s_keylatch[i]--;
    }
    if (frame % 300 == 0) {
        extern unsigned int wos_pad_polls[2], wos_pad_pressed[2], wos_pad_last[2];
        wos_log("[input] SetSignal %lu us, drains %lu us, peeks %lu us in 300 frames",
                (unsigned long)((uint64_t)s_t_sig * 1000000u / wos_tb_hz()),
                (unsigned long)((uint64_t)s_t_drain * 1000000u / wos_tb_hz()),
                (unsigned long)((uint64_t)s_t_peek * 1000000u / wos_tb_hz()));
        s_t_sig = s_t_drain = s_t_peek = 0;
        wos_log("[input] drains: %u on mail seen (%u found none), %u by timer (%u of them with mail); pad 1 polled %u, %u with buttons (last %04x)",
                s_peek_drains, s_peek_empty, s_timer_drains, s_timer_mail,
                wos_pad_polls[0], wos_pad_pressed[0], wos_pad_last[0]);
        wos_pad_polls[0] = wos_pad_pressed[0] = 0;
    }
    if (win && win->UserPort) {
        struct IntuiMessage *m;
        uint32_t tp = wos_tb_lo();
        int peek = port_has_message(win->UserPort), got = 0;
        s_t_peek += wos_tb_lo() - tp;
        if (!peek && frame % 150 != 0)  /* the peek has missed nothing so far */
            goto ports;
        tp = wos_tb_lo();
        if (peek) s_peek_drains++; else s_timer_drains++;
        while ((m = (struct IntuiMessage *)GetMsg(win->UserPort)) != NULL) {
            got = 1;
            ULONG cls  = m->Class;
            UWORD code = m->Code;
            UWORD qual = m->Qualifier;
            ReplyMsg((struct Message *)m);
            if (cls == IDCMP_RAWKEY)
                act |= handle_key(code, qual);
            else if (cls == IDCMP_CLOSEWINDOW)
                act |= WOS_ACT_QUIT;
            else if (cls == IDCMP_INACTIVEWINDOW)
                memset(s_keydown, 0, sizeof(s_keydown));
        }
        s_t_drain += wos_tb_lo() - tp;
        if (got && !peek)
            s_timer_mail++;
        if (peek && !got)
            s_peek_empty++;
    }
ports:

    if (s_joyports) {
        static unsigned turn;
        if (++turn & 1) read_port(1, 0);
        else            read_port(0, 1);
    }
    return act;
}

void wos_input_read_pad(int pad, WosPadState *st)
{
    uint16_t held;
    int xi;

    st->lx = st->ly = st->rx = st->ry = 128;
    held = xi_pad(pad, st, &xi);
    if (pad == 0) {
        held |= keyboard_buttons() | s_port_buttons[0];
        st->connected = 1;
    } else {
        held |= s_port_buttons[1];
        st->connected = s_port_live[1] || xi;
    }
    st->buttons = (uint16_t)~held;
}
