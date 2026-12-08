| cdhelper.s -- the 68k process that reads the disc image for wos_cdasync.c.
|
| A read the PPC asked the 68k for through a DOS packet cost it two PPC->68k
| calls (PutMsg, GetMsg: 1-5 ms each, tens of ms while the 68k is busy with
| the disk), every ~13 frames in a Tekken 3 fight. This process does the
| reads itself: the PPC writes a request into a control block and later finds
| it done there, both plain memory, no 68k call while the game runs.
|
| Copied by wos_cdasync.c into chip memory (the Amiga's own) with the
| control block's address in ctlptr, started by CreateNewProc, stopped by
| the quit word. Control block, longwords (in the PPC's memory, as the DOS
| packets were):
|     0 DOSBase   4 file handle (BPTR)   8 request number   12 file position
|    16 buffer   20 length   24 done number   28 bytes read (or -1)
|    32 quit   36 state (1 running, 2 gone)   40 our stack's top
|    44 the stack CreateNewProc gave us   48 most bytes a Read (0: all)
|    52 pause: set while the PPC waits on MiniGL's host (a texture upload)
|
| Assemble: m68k-amigaos-as -m68020 --register-prefix-optional cdhelper.s -o cdhelper.o
|           m68k-amigaos-objcopy -O binary -j .text cdhelper.o cdhelper.bin
| then make cdhelper.h from it (tools/bin2h.py cdhelper.bin wos_cdhelper).

        .text
start:
        move.l  ctlptr(pc),a5
        | A process WiiStation creates gets its stack in the PPC card's
        | memory (Sonnet's AllocMem patch), where 68k reads of return
        | addresses came back wrong: ours is in the Amiga's own memory,
        | taken before any call.
        move.l  sp,44(a5)
        move.l  40(a5),sp
        moveq   #-1,d6                  | the file position: not known
        bsr     clear
        moveq   #1,d0
        move.l  d0,36(a5)               | running
        bsr     clear
loop:
        bsr     clear                   | the PPC's writes, not our cache's
        tst.l   32(a5)
        bne.w   quit
        move.l  8(a5),d7
        cmp.l   24(a5),d7
        beq.w   idle
        move.l  0(a5),a6
        move.l  12(a5),d4
        cmp.l   d6,d4
        beq.s   noseek
        moveq   #-1,d6
        move.l  4(a5),d1
        move.l  d4,d2
        moveq   #-1,d3                  | OFFSET_BEGINNING
        jsr     -66(a6)                 | Seek
        addq.l  #1,d0
        beq.s   failed                  | -1: it failed
noseek:
        | In pieces of at most the chunk (0: all at once). The disk read
        | keeps the 68k busy (PIO). MiniGL's host (priority -1) polls,
        | so it only runs when we sleep: between pieces, while the PPC
        | waits in a texture upload for the host to retire GPU work.
        move.l  16(a5),a4               | where the next piece goes
        move.l  20(a5),a3               | bytes still to read
        moveq   #0,d5                   | bytes read
piece:
        move.l  a3,d3
        move.l  48(a5),d0
        beq.s   sized
        cmp.l   d0,d3
        bls.s   sized
        move.l  d0,d3
sized:
        move.l  4(a5),d1
        move.l  a4,d2
        jsr     -42(a6)                 | Read
        tst.l   d0
        bmi.s   failed2
        beq.s   read
        add.l   d0,d5
        add.l   d0,a4
        sub.l   d0,a3
        cmp.l   d0,d3
        bne.s   read                    | short: the end of the file
        move.l  a3,d0
        beq.s   read
        bsr     clear
        tst.l   52(a5)                  | the PPC waits in a texture upload:
        beq.s   piece                   | MiniGL's host needs the 68k
        moveq   #1,d1
        jsr     -198(a6)                | Delay(1)
        bra.s   piece
read:
        move.l  d4,d6
        add.l   d5,d6
        bra.s   finish
failed:
        moveq   #-1,d5
        bra.s   finish
failed2:
        moveq   #-1,d5
        moveq   #-1,d6
finish:
        bsr     clear                   | the data out of our cache
        move.l  d5,28(a5)
        move.l  d7,24(a5)               | done
        bsr     clear
        bra.w   loop
idle:
        move.l  0(a5),a6
        moveq   #1,d1
        jsr     -198(a6)                | Delay(1): 1/50 s
        bra.w   loop
quit:
        move.l  4.w,a6
        jsr     -132(a6)                | Forbid: the PPC frees us once it sees state 2
        moveq   #2,d0
        move.l  d0,36(a5)
        bsr     clear
        move.l  44(a5),sp
        moveq   #0,d0
        rts

clear:
        move.l  a6,-(sp)
        move.l  4.w,a6
        jsr     -636(a6)                | CacheClearU
        move.l  (sp)+,a6
        rts

        .balign 4
ctlptr: .long   0x43544c21              | "CTL!": the control block's address goes here
