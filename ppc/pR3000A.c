/*  Pcsx - Pc Psx Emulator
 *  Copyright (C) 1999-2003  Pcsx Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

#ifndef __WARPOS__
#include <gccore.h>
#endif
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>

#include "../psxcommon.h"
#include "ppc.h"
#include "reguse.h"
#include "pR3000A.h"
#include "../gpu.h"
#include "../r3000a.h"
#include "../psxhle.h"
#include "../Gamecube/DEBUG.h"
#ifdef __WARPOS__
#include "../WarpOS/wos_sys.h"
#else
#include "../Gamecube/MEM2.h"
#include <ogc/lwp_heap.h>
#endif

//#define printFunctionLog() { \
//    sprintf(txtbuffer, "recFunction %s\n", __FUNCTION__); \
//    printFunctionName(); \
//}
#define printFunctionLog()

/* variable declarations */
static u32 psxRecLUT[0x010000];
//static char recMem[RECMEM_SIZE] __attribute__((aligned(32)));	/* the recompiled blocks will be here */
#ifdef __WARPOS__
/* The PPC's own memory, allocated once at recInit: on a Sonnet the PPC can
 * execute only from there. */
static char *recMem;	/* the recompiled blocks will be here */
static char* recRAM;	/* and the ptr to the blocks here */
static char* recROM;
#else
static char *recMem = RECMEM2_LO;	/* the recompiled blocks will be here */
//static char recRAM[0x200000] __attribute__((aligned(32)));	/* and the ptr to the blocks here */
//static char recROM[0x080000] __attribute__((aligned(32)));	/* and here */
static char* recRAM = (char*)LIGHTREC_BUF_LO;
static char* recROM = (char*)LIGHTREC_BUF_LO + 0x200000;
#endif

static u32 pc;			/* recompiler pc */
static u32 pcold;		/* recompiler oldpc */
static int count;		/* recompiler intruction count */
static int branch;		/* set for branch */
static u32 target;		/* branch target */
static u32 resp;
static u32 cop2readypc = 0;
static u32 idlecyclecount = 0;
static iRegisters iRegs[34];
static iRegisters iRegsTmp[34];
//static s32 cycleMult;
#define cycleMult CYCLE_MULT_DEFAULT

int psxCP2time[64] = {
        2 , 16, 1 , 1 , 1 , 1 , 8 , 1 , // 00
        1 , 1 , 1 , 1 , 6 , 1 , 1 , 1 , // 08
        8 , 8 , 8 , 19, 13, 1 , 44, 1 , // 10
        1 , 1 , 1 , 17, 11, 1 , 14, 1 , // 18
        30, 1 , 1 , 1 , 1 , 1 , 1 , 1 , // 20
        5 , 8 , 17, 1 , 1 , 5 , 6 , 1 , // 28
        23, 1 , 1 , 1 , 1 , 1 , 1 , 1 , // 30
        1 , 1 , 1 , 1 , 1 , 6 , 5 , 39  // 38
};

static void (*recBSC[64])();
static void (*recSPC[64])();
static void (*recREG[32])();
static void (*recCP0[32])();
static void (*recCP2[64])(struct psxCP2Regs *regs);
static void (*recCP2BSC[32])(struct psxCP2Regs *regs);

static HWRegister HWRegisters[NUM_HW_REGISTERS];
// added xjsxjs197 start
static HWRegister HWRegistersTmp[NUM_HW_REGISTERS];
// added xjsxjs197 end
static int HWRegUseCount;
static int DstCPUReg;
static int UniqueRegAlloc;

#ifdef __WARPOS__
/* Pinned PSX registers (SetEnv WSX_PIN n, the n busiest of wos_pin_order):
 * each lives in its own host register (r29 down) across blocks. Inside the
 * translated code that host register is the register's home: a block
 * neither loads it at its start nor stores it at a linked end. psxRegs.GPR
 * holds it only where C may look: a full flush before a C call stores it
 * (it starts every block dirty), the exit stub's branch test and the
 * dispatcher's way back to execute() store all of them, and the entry stub
 * (wos_entry_stub) loads them when execute() starts translated code. */
#define WOS_PIN_MAX 12
static const int wos_pin_order[] = { 2, 3, 4, 8, 5, 12, 25, 9, 11, 10, 17, 16, 29, 31 };
static int wos_pin_n = -1;
static int wos_pin_reg[WOS_PIN_MAX];    /* PSX register */
static int wos_pin_host[NUM_REGISTERS]; /* host register of a pinned PSX register (and LO, HI), else 0 */
static int wos_pin_exit;                /* flushing for a block end: no stores of pinned registers */
static u32 wos_entry_stub;
u32 wos_entry_to;

static void wos_pin_setup(void)
{
	int i;
	if (wos_pin_n >= 0)
		return;
	wos_pin_n = wos_env_int("WSX_PIN", 8);
	if (wos_pin_n < 0) wos_pin_n = 0;
	if (wos_pin_n > WOS_PIN_MAX) wos_pin_n = WOS_PIN_MAX;
	for (i = 0; i < wos_pin_n; i++) {
		wos_pin_reg[i] = wos_pin_order[i];
		wos_pin_host[wos_pin_order[i]] = 29 - i;
	}
	wos_log("dynarec: %d PSX registers pinned to host registers", wos_pin_n);
}

#define IsPinned(reg) (wos_pin_host[reg] != 0)
#define wos_pin_exit_on() wos_pin_exit

/* every pinned register into psxRegs.GPR, or back out of it (r31 = &psxRegs) */
static void wos_pin_out(void)
{
	int i;
	for (i = 0; i < wos_pin_n; i++)
		STW(29 - i, OFFSET(&psxRegs, &psxRegs.GPR.r[wos_pin_reg[i]]), 31);
}

static void wos_pin_in(void)
{
	int i;
	for (i = 0; i < wos_pin_n; i++)
		LWZ(29 - i, OFFSET(&psxRegs, &psxRegs.GPR.r[wos_pin_reg[i]]), 31);
}
#else
#define IsPinned(reg) 0
#define wos_pin_exit_on() 0
#endif

static int GetFreeHWReg();
static void InvalidateCPURegs();
static void DisposeHWReg(int index);
static void FlushHWReg(int index);
static void FlushAllHWReg();
static void MapPsxReg32(int reg);
static void FlushPsxReg32(int hwreg);
static int UpdateHWRegUsage(int hwreg, int usage);
static int GetHWReg32(int reg);
static int PutHWReg32(int reg);
static int GetSpecialIndexFromHWRegs(int which);
static int GetHWRegFromCPUReg(int cpureg);
static int MapRegSpecial(int which);
static void FlushRegSpecial(int hwreg);
static int GetHWRegSpecial(int which);
static int PutHWRegSpecial(int which);
__inline static void recRecompile();
static void recRecompileInit();
static void recError();

#ifdef DISP_DEBUG
// used in debug.c for dynarec free space printing
u32 dyna_used = 0;
u32 dyna_total = RECMEM_SIZE;
#endif // DISP_DEBUG

/* --- Generic register mapping --- */

static int GetFreeHWReg()
{
	int index;

	if (DstCPUReg != -1) {
		index = GetHWRegFromCPUReg(DstCPUReg);
		DstCPUReg = -1;
	} else {
		int i;
	    // LRU algorith with a twist ;)
	    for (i=0; i<NUM_HW_REGISTERS-1; i++) {
		    if (!(HWRegisters[i].usage & HWUSAGE_RESERVED) && !HWRegisters[i].pin) {
			    break;
		    }
	    }

	    int least = HWRegisters[i].lastUsed; index = i;
	    for (; i<NUM_HW_REGISTERS; i++) {
		    if (!(HWRegisters[i].usage & HWUSAGE_RESERVED) && !HWRegisters[i].pin) {
			    if (HWRegisters[i].usage == HWUSAGE_NONE && HWRegisters[i].code >= 13) {
				    index = i;
				    break;
			    }
			    else if (HWRegisters[i].lastUsed < least) {
				    least = HWRegisters[i].lastUsed;
				    index = i;
			    }
		    }
	    }

		 // Cycle the registers
		 if (HWRegisters[index].usage == HWUSAGE_NONE) {
			for (; i<NUM_HW_REGISTERS; i++) {
				if (!(HWRegisters[i].usage & HWUSAGE_RESERVED) && !HWRegisters[i].pin) {
					if (HWRegisters[i].usage == HWUSAGE_NONE &&
						 HWRegisters[i].code >= 13 &&
						 HWRegisters[i].lastUsed < least) {
						least = HWRegisters[i].lastUsed;
						index = i;
						break;
					}
				}
			}
		 }
	}

/*	if (HWRegisters[index].code < 13 && HWRegisters[index].code > 3) {
		SysPrintf("Allocating volatile register %i\n", HWRegisters[index].code);
	}
	if (HWRegisters[index].usage != HWUSAGE_NONE) {
		SysPrintf("RegUse too big. Flushing %i\n", HWRegisters[index].code);
	}*/
	#ifdef DISP_DEBUG
	if (HWRegisters[index].usage & (HWUSAGE_RESERVED | HWUSAGE_HARDWIRED)) {
		if (HWRegisters[index].usage & HWUSAGE_RESERVED) {
			//SysPrintf("Error! Trying to map a new register to a reserved register (r%i)",
			//			HWRegisters[index].code);
			//PRINT_LOG1("Error! Trying to map a new register to a reserved register (r%i)",
			//			HWRegisters[index].code);
		}
		if (HWRegisters[index].usage & HWUSAGE_HARDWIRED) {
			//SysPrintf("Error! Trying to map a new register to a hardwired register (r%i)",
			//			HWRegisters[index].code);
			//PRINT_LOG1("Error! Trying to map a new register to a hardwired register (r%i)",
			//			HWRegisters[index].code);
		}
	}
	#endif

	if (HWRegisters[index].lastUsed != 0) {
		UniqueRegAlloc = 0;
	}

	// Make sure the register is really flushed!
	FlushHWReg(index);
	HWRegisters[index].usage = HWUSAGE_NONE;
	HWRegisters[index].flush = NULL;

	return index;
}

static void FlushHWReg(int index)
{
	if (index < 0) return;
	if (HWRegisters[index].usage == HWUSAGE_NONE) return;

	if (HWRegisters[index].flush) {
		HWRegisters[index].usage |= HWUSAGE_RESERVED;
		HWRegisters[index].flush(index);
		HWRegisters[index].flush = NULL;
	}

	if (HWRegisters[index].usage & HWUSAGE_HARDWIRED) {
		HWRegisters[index].usage &= ~(HWUSAGE_READ | HWUSAGE_WRITE);
	} else {
		HWRegisters[index].usage = HWUSAGE_NONE;
	}
}

// get rid of a mapped register without flushing the contents to the memory
static void DisposeHWReg(int index)
{
	if (index < 0) return;
	if (HWRegisters[index].usage == HWUSAGE_NONE) return;

	HWRegisters[index].usage &= ~(HWUSAGE_READ | HWUSAGE_WRITE);
	#ifdef DISP_DEBUG
	if (HWRegisters[index].usage == HWUSAGE_NONE) {
		//SysPrintf("Error! not correctly disposing register (r%i)", HWRegisters[index].code);
		//PRINT_LOG1("Error! not correctly disposing register (r%i)", HWRegisters[index].code);
	}
	#endif

	FlushHWReg(index);
}

// operated on cpu registers
__inline static void FlushCPURegRange(int start, int end)
{
	int i;

	if (end <= 0) end = 31;
	if (start <= 0) start = 0;

	for (i=0; i<NUM_HW_REGISTERS; i++) {
		if (HWRegisters[i].code >= start && HWRegisters[i].code <= end)
			if (HWRegisters[i].flush)
				FlushHWReg(i);
	}

	for (i=0; i<NUM_HW_REGISTERS; i++) {
		if (HWRegisters[i].code >= start && HWRegisters[i].code <= end)
			FlushHWReg(i);
	}
}

static void FlushAllHWReg()
{
	FlushCPURegRange(0,31);
}

static void InvalidateCPURegs()
{
	FlushCPURegRange(0,12);
}

/* --- Mapping utility functions --- */

static void MoveHWRegToCPUReg(int cpureg, int hwreg)
{
	int dstreg;

	if (HWRegisters[hwreg].code == cpureg)
		return;

	dstreg = GetHWRegFromCPUReg(cpureg);

	HWRegisters[dstreg].usage &= ~(HWUSAGE_HARDWIRED | HWUSAGE_ARG);
	if (HWRegisters[hwreg].usage & (HWUSAGE_READ | HWUSAGE_WRITE)) {
		FlushHWReg(dstreg);
		MR(HWRegisters[dstreg].code, HWRegisters[hwreg].code);
	} else {
		if (HWRegisters[dstreg].usage & (HWUSAGE_READ | HWUSAGE_WRITE)) {
			MR(HWRegisters[hwreg].code, HWRegisters[dstreg].code);
		}
		else if (HWRegisters[dstreg].usage != HWUSAGE_NONE) {
			FlushHWReg(dstreg);
		}
	}

	HWRegisters[dstreg].code = HWRegisters[hwreg].code;
	HWRegisters[hwreg].code = cpureg;
}

static int UpdateHWRegUsage(int hwreg, int usage)
{
	HWRegisters[hwreg].lastUsed = ++HWRegUseCount;
	if (usage & HWUSAGE_WRITE) {
		HWRegisters[hwreg].usage &= ~HWUSAGE_CONST;
	}
	if (!(usage & HWUSAGE_INITED)) {
		HWRegisters[hwreg].usage &= ~HWUSAGE_INITED;
	}
	HWRegisters[hwreg].usage |= usage;

	return HWRegisters[hwreg].code;
}

static int GetHWRegFromCPUReg(int cpureg)
{
	int i;
	for (i=0; i<NUM_HW_REGISTERS; i++) {
		if (HWRegisters[i].code == cpureg) {
			return i;
		}
	}

	//SysPrintf("Error! Register location failure (r%i)", cpureg);
	//PRINT_LOG1("Error! Register location failure (r%i)", cpureg);
	return 0;
}

// this function operates on cpu registers
void SetDstCPUReg(int cpureg)
{
	DstCPUReg = cpureg;
}

static void ReserveArgs(int args)
{
	int i;

	for (i=0; i<args; i++) {
		int index = GetHWRegFromCPUReg(3+i);
		HWRegisters[index].usage |= HWUSAGE_RESERVED | HWUSAGE_HARDWIRED | HWUSAGE_ARG;
	}
}

static void ReleaseArgs()
{
	int i;

	for (i=0; i<NUM_HW_REGISTERS; i++) {
		if (HWRegisters[i].usage & HWUSAGE_ARG) {
			//HWRegisters[i].usage = HWUSAGE_NONE;
			//HWRegisters[i].flush = NULL;
			HWRegisters[i].usage &= ~(HWUSAGE_RESERVED | HWUSAGE_HARDWIRED | HWUSAGE_ARG);
			FlushHWReg(i);
		}
	}
}

/* --- Psx register mapping --- */

static void MapPsxReg32(int reg)
{
    int hwreg;
#ifdef __WARPOS__
    if (IsPinned(reg)) {        /* always its own host register, which holds nothing else */
        hwreg = GetHWRegFromCPUReg(wos_pin_host[reg]);
        FlushHWReg(hwreg);
        HWRegisters[hwreg].usage = HWUSAGE_NONE;
        HWRegisters[hwreg].flush = NULL;
    } else
#endif
    hwreg = GetFreeHWReg();
    HWRegisters[hwreg].flush = FlushPsxReg32;
    HWRegisters[hwreg].private = reg;

    #ifdef DISP_DEBUG
    if (iRegs[reg].reg != -1) {
        //SysPrintf("error: double mapped psx register");
        //PRINT_LOG("error: double mapped psx register");
    }
    #endif

    iRegs[reg].reg = hwreg;
    iRegs[reg].state |= ST_MAPPED;
}

static void FlushPsxReg32(int hwreg)
{
	int reg = HWRegisters[hwreg].private;

    #ifdef DISP_DEBUG
	if (iRegs[reg].reg == -1) {
		//SysPrintf("error: flushing unmapped psx register");
		//PRINT_LOG("error: flushing unmapped psx register");
	}
	#endif

	if ((HWRegisters[hwreg].usage & HWUSAGE_WRITE) && !(HWRegisters[hwreg].pin && wos_pin_exit_on())) {
		if (branch) {
			/*int reguse = nextPsxRegUse(pc-8, reg);
			if (reguse == REGUSE_NONE || (reguse & REGUSE_READ))*/ {
				STW(HWRegisters[hwreg].code, OFFSET(&psxRegs, &psxRegs.GPR.r[reg]), GetHWRegSpecial(PSXREGS));
			}
		} else {
			int reguse = nextPsxRegUse(pc-4, reg);
			if (reguse == REGUSE_NONE || (reguse & REGUSE_READ)) {
				STW(HWRegisters[hwreg].code, OFFSET(&psxRegs, &psxRegs.GPR.r[reg]), GetHWRegSpecial(PSXREGS));
			}
		}
	}

	iRegs[reg].reg = -1;
	iRegs[reg].state = ST_UNK;
}

static int GetHWReg32(int reg)
{
	int usage = HWUSAGE_PSXREG | HWUSAGE_READ;

	if (reg == 0) {
		return GetHWRegSpecial(REG_RZERO);
	}
	if (!IsMapped(reg)) {
		usage |= HWUSAGE_INITED;
		MapPsxReg32(reg);

		HWRegisters[iRegs[reg].reg].usage |= HWUSAGE_RESERVED;
		if (IsConst(reg)) {
			LIW(HWRegisters[iRegs[reg].reg].code, iRegs[reg].k);
			usage |= HWUSAGE_WRITE | HWUSAGE_CONST;
			//iRegs[reg].state &= ~ST_CONST;
		}
		else {
			LWZ(HWRegisters[iRegs[reg].reg].code, OFFSET(&psxRegs, &psxRegs.GPR.r[reg]), GetHWRegSpecial(PSXREGS));
		}
		HWRegisters[iRegs[reg].reg].usage &= ~HWUSAGE_RESERVED;
	}
	else if (DstCPUReg != -1) {
		int dst = DstCPUReg;
		DstCPUReg = -1;

		if (HWRegisters[iRegs[reg].reg].code < 13) {
			MoveHWRegToCPUReg(dst, iRegs[reg].reg);
		} else {
			MR(DstCPUReg, HWRegisters[iRegs[reg].reg].code);
		}
	}

	DstCPUReg = -1;

	return UpdateHWRegUsage(iRegs[reg].reg, usage);
}

static int PutHWReg32(int reg)
{
	int usage = HWUSAGE_PSXREG | HWUSAGE_WRITE;
	if (reg == 0) {
		return PutHWRegSpecial(REG_WZERO);
	}

#ifdef __WARPOS__
	if (DstCPUReg != -1 && IsPinned(reg)) {    /* the value is in DstCPUReg: into its home */
		int src = DstCPUReg, h;
		DstCPUReg = -1;
		h = PutHWReg32(reg);
		MR(HWRegisters[h].code, src);
		return h;
	}
#endif
	if (DstCPUReg != -1 && IsMapped(reg)) {
		if (HWRegisters[iRegs[reg].reg].code != DstCPUReg) {
			int tmp = DstCPUReg;
			DstCPUReg = -1;
			DisposeHWReg(iRegs[reg].reg);
			DstCPUReg = tmp;
		}
	}
	if (!IsMapped(reg)) {
		usage |= HWUSAGE_INITED;
		MapPsxReg32(reg);
	}

	DstCPUReg = -1;
	iRegs[reg].state &= ~ST_CONST;

	return UpdateHWRegUsage(iRegs[reg].reg, usage);
}

/* --- Special register mapping --- */

static int GetSpecialIndexFromHWRegs(int which)
{
	int i;
	for (i=0; i<NUM_HW_REGISTERS; i++) {
		if (HWRegisters[i].usage & HWUSAGE_SPECIAL) {
			if (HWRegisters[i].private == which) {
				return i;
			}
		}
	}
	return -1;
}

static int MapRegSpecial(int which)
{
	int hwreg = GetFreeHWReg();
	HWRegisters[hwreg].flush = FlushRegSpecial;
	HWRegisters[hwreg].private = which;

	return hwreg;
}

static void FlushRegSpecial(int hwreg)
{
	int which = HWRegisters[hwreg].private;

	if (!(HWRegisters[hwreg].usage & HWUSAGE_WRITE))
		return;

	switch (which) {
		case CYCLECOUNT:
			STW(HWRegisters[hwreg].code, OFFSET(&psxRegs, &psxRegs.cycle), GetHWRegSpecial(PSXREGS));
			break;
		case PSXPC:
			STW(HWRegisters[hwreg].code, OFFSET(&psxRegs, &psxRegs.pc), GetHWRegSpecial(PSXREGS));
			break;
		case TARGET:
			STW(HWRegisters[hwreg].code, 0, GetHWRegSpecial(TARGETPTR));
			break;
	}
}

static int GetHWRegSpecial(int which)
{
	int index = GetSpecialIndexFromHWRegs(which);
	int usage = HWUSAGE_READ | HWUSAGE_SPECIAL;

	if (index == -1) {
		usage |= HWUSAGE_INITED;
		index = MapRegSpecial(which);

		HWRegisters[index].usage |= HWUSAGE_RESERVED;
		switch (which) {
			case PSXREGS:
			case PSXMEM:
				//SysPrintf("error! shouldn't be here!\n");
				//PRINT_LOG1("GetHWRegSpecial which:%d : error! shouldn't be here!", which);
				//HWRegisters[index].flush = NULL;
				//LIW(HWRegisters[index].code, (u32)&psxRegs);
				break;
			case TARGETPTR:
				HWRegisters[index].flush = NULL;
				LIW(HWRegisters[index].code, (u32)&target);
				break;
			case REG_RZERO:
				HWRegisters[index].flush = NULL;
				LIW(HWRegisters[index].code, 0);
				break;
			case RETVAL:
				MoveHWRegToCPUReg(3, index);
				/*reg = GetHWRegFromCPUReg(3);
				HWRegisters[reg].code = HWRegisters[index].code;
				HWRegisters[index].code = 3;*/
				HWRegisters[index].flush = NULL;

				usage |= HWUSAGE_RESERVED;
				break;

			case CYCLECOUNT:
				LWZ(HWRegisters[index].code, OFFSET(&psxRegs, &psxRegs.cycle), GetHWRegSpecial(PSXREGS));
				break;
			case PSXPC:
				LWZ(HWRegisters[index].code, OFFSET(&psxRegs, &psxRegs.pc), GetHWRegSpecial(PSXREGS));
				break;
			case TARGET:
				LWZ(HWRegisters[index].code, 0, GetHWRegSpecial(TARGETPTR));
				break;
			default:
			    //SysPrintf("Error: Unknown special register in GetHWRegSpecial()\n");
				//PRINT_LOG1("GetHWRegSpecial which:%d : Error: Unknown special register in GetHWRegSpecial()", which);
				break;
		}
		HWRegisters[index].usage &= ~HWUSAGE_RESERVED;
	}
	else if (DstCPUReg != -1) {
		int dst = DstCPUReg;
		DstCPUReg = -1;

		MoveHWRegToCPUReg(dst, index);
	}

	return UpdateHWRegUsage(index, usage);
}

static int PutHWRegSpecial(int which)
{
	int index = GetSpecialIndexFromHWRegs(which);
	int usage = HWUSAGE_WRITE | HWUSAGE_SPECIAL;

	if (DstCPUReg != -1 && index != -1) {
		if (HWRegisters[index].code != DstCPUReg) {
			int tmp = DstCPUReg;
			DstCPUReg = -1;
			DisposeHWReg(index);
			DstCPUReg = tmp;
		}
	}
	switch (which) {
		case PSXREGS:
		case TARGETPTR:
            //SysPrintf("Error: Read-only special register in PutHWRegSpecial()\n");
            //PRINT_LOG1("PutHWRegSpecial which:%d : Error: Read-only special register in PutHWRegSpecial()", which);
		case REG_WZERO:
			if (index >= 0) {
					if (HWRegisters[index].usage & HWUSAGE_WRITE)
						break;
			}
			index = MapRegSpecial(which);
			HWRegisters[index].flush = NULL;
			break;
		default:
			if (index == -1) {
				usage |= HWUSAGE_INITED;
				index = MapRegSpecial(which);

				HWRegisters[index].usage |= HWUSAGE_RESERVED;
				switch (which) {
					case ARG1:
					case ARG2:
					case ARG3:
						MoveHWRegToCPUReg(3+(which-ARG1), index);
						/*reg = GetHWRegFromCPUReg(3+(which-ARG1));

						if (HWRegisters[reg].usage != HWUSAGE_NONE) {
							HWRegisters[reg].usage &= ~(HWUSAGE_HARDWIRED | HWUSAGE_ARG);
							if (HWRegisters[reg].flush != NULL && HWRegisters[reg].usage & (HWUSAGE_WRITE | HWUSAGE_READ)) {
								MR(HWRegisters[index].code, HWRegisters[reg].code);
							} else {
								FlushHWReg(reg);
							}
						}
						HWRegisters[reg].code = HWRegisters[index].code;
						if (!(HWRegisters[index].code >= 3 && HWRegisters[index].code <=31))
							SysPrintf("Error! Register allocation");
						HWRegisters[index].code = 3+(which-ARG1);*/
						HWRegisters[index].flush = NULL;

						usage |= HWUSAGE_RESERVED | HWUSAGE_HARDWIRED | HWUSAGE_ARG;
						break;
				}
			}
			HWRegisters[index].usage &= ~HWUSAGE_RESERVED;
			break;
	}

	DstCPUReg = -1;

	return UpdateHWRegUsage(index, usage);
}

static void MapConst(int reg, u32 _const) {
	if (reg == 0)
		return;
	if (IsConst(reg) && iRegs[reg].k == _const)
		return;

	DisposeHWReg(iRegs[reg].reg);
	iRegs[reg].k = _const;
	iRegs[reg].state = ST_CONST;
}

static void MapCopy(int dst, int src)
{
    // do it the lazy way for now
    MR(PutHWReg32(dst), GetHWReg32(src));
}

static void iFlushReg(u32 nextpc, int reg) {
	if (!IsMapped(reg) && IsConst(reg)) {
		GetHWReg32(reg);
	}
#ifdef __WARPOS__
	/* a pinned register stays in its home on the way to a block end: the
	 * last flush decides (stored for a C call, kept for a linked end) */
	if (IsPinned(reg) && (nextpc || wos_pin_exit))
		return;
#endif
	if (IsMapped(reg)) {
		if (nextpc) {
			int use = nextPsxRegUse(nextpc, reg);
			if ((use & REGUSE_RW) == REGUSE_WRITE) {
				DisposeHWReg(iRegs[reg].reg);
			} else {
				FlushHWReg(iRegs[reg].reg);
			}
		} else {
			FlushHWReg(iRegs[reg].reg);
		}
	}
}

static void iFlushRegs(u32 nextpc) {
	int i;

	for (i=1; i<NUM_REGISTERS; i++) {
		iFlushReg(nextpc, i);
	}
}

#ifdef __WARPOS__
/* A block end into translated code (a linked exit, the dispatcher): every
 * pinned register in its home -- loaded again when a C call or an
 * eviction took it out, a constant made -- and none of them stored. */
static void wos_pin_exit_flush(void)
{
	int i;
	wos_pin_exit = 1;
	for (i = 0; i < wos_pin_n; i++) {
		int r = wos_pin_reg[i];
		if (!IsMapped(r))
			GetHWReg32(r);
	}
	iFlushRegs(0);
	FlushAllHWReg();
	wos_pin_exit = 0;
}
#endif

#ifdef __WARPOS__
/* The block-to-block dispatcher, emitted at the start of the code buffer
 * (recReset): a block ends by branching here instead of returning through
 * recRun (18 registers stored and loaded again for every block, some
 * 60000 times a frame). It jumps to the next block's code when there is
 * some, and goes back to execute() to compile, to stop, or when the
 * I-cache was flushed. SetEnv WSX_DISPATCH 0: back to execute() always. */
static u32 wos_dispatch;

static void wos_emit_exit(void)
{
	if (((u32)returnPC & 0x1fffffc) == (u32)returnPC) {
		BA((u32)returnPC);
	} else {
		LIW(0, (u32)returnPC);
		MTLR(0);
		BLR();
	}
}

static void wos_emit_dispatch(void)
{
	u32 *x1, *x2, *x3, *x4;

	wos_dispatch = 0;
	if (!wos_env_int("WSX_DISPATCH", 1))
		return;
	wos_dispatch = (u32)ppcPtr;
	LWZ(3, OFFSET(&psxRegs, &psxRegs.pc), 31);  /* recRun keeps &psxRegs in r31 */
	LIW(4, (u32)&stop);
	LWZ(4, 0, 4);
	CMPLWI(4, 0);
	BNE_L(x1);
	LBZ(4, OFFSET(&psxRegs, &psxRegs.ICache_valid), 31);
	CMPLWI(4, 0);
	BEQ_L(x2);
	RLWINM(4, 3, 18, 14, 29);       /* (pc >> 16) * 4 */
	LIW(5, (u32)psxRecLUT);
	LWZX(5, 5, 4);
	CMPLWI(5, 0);
	BEQ_L(x3);
	RLWINM(4, 3, 0, 16, 31);        /* pc & 0xffff */
	LWZX(6, 5, 4);
	CMPLWI(6, 0);
	BEQ_L(x4);
	MTCTR(6);
	BCTR();
	B_DST(x1);
	B_DST(x2);
	B_DST(x3);
	B_DST(x4);
	wos_pin_out();
	wos_emit_exit();
	wos_cache_flush_code((void *)wos_dispatch, (u32)ppcPtr - wos_dispatch);
}
#endif

#ifdef __WARPOS__
/* The end of a block: psxBranchTest only when an event is due (its gate,
 * psxRegs.cycle against wos_next_event, done here instead of in a call some
 * 36000 times a frame). A branch back keeps the call, for the idle-loop
 * finder. SetEnv WSX_NOGATE 1: the call always, as before. */
extern int wos_nogate;
static u32 wos_stub_bt, wos_stub_bt_gated, wos_stub_bt_back;
static u32 wos_stub_exit_gated, wos_stub_exit_back;
static void wos_emit_bl(u32 target);

/* Two shared stubs: psxBranchTest with the link kept, and the same behind
 * the gate (returns at once while cycle < wos_next_event). Emitted once at
 * the start of the code buffer, so a block end costs one bl. */
static void wos_emit_bt_stubs(void)
{
	u32 start = (u32)ppcPtr;
	u32 *call;
	extern int wos_idle_on;
	/* a backward branch: the call while the idle-loop finder looks
	 * (WarpOS/wos_idle.c), else the gate as for the others */
	wos_stub_bt_back = (u32)ppcPtr;
	LIW(3, (u32)&wos_idle_on);
	LWZ(3, 0, 3);
	CMPWI(3, 0);
	BNE_L(call);
	wos_stub_bt_gated = (u32)ppcPtr;
	LWZ(3, OFFSET(&psxRegs, &psxRegs.cycle), 31);
	LIW(4, (u32)&wos_next_event);
	LWZ(4, 0, 4);
	SUBF(3, 4, 3);                  /* cycle - next event */
	CMPWI(3, 0);
	INSTR = 0x4d800020;             /* bltlr: not due */
	B_DST(call);
	wos_stub_bt = (u32)ppcPtr;
	MFLR(0);
	STWU(1, -16, 1);
	STW(0, 20, 1);
	LIW(12, (u32)psxBranchTest);
	MTCTR(12);
	BCTRL();
	LWZ(0, 20, 1);
	MTLR(0);
	ADDI(1, 1, 16);
	BLR();

	/* The end of a j/jal/branch block: bl here with r4 its cycles and r5
	 * the target's code (its psxRecLUT entry, 0 when not compiled); the
	 * word after the bl is the target pc, read through the link register
	 * only on the slow paths. Adds the cycles, takes the branch test when
	 * due (backward: also while the idle-loop finder looks), and otherwise
	 * goes straight on to the target's code: the dispatcher only for a
	 * target not yet compiled or after the branch test, which also covers
	 * stop and a flushed I-cache (both come with WOS_EVENT_NOW). No pc
	 * store on the way through, and the next event r31-relative when it
	 * lies within 32 KB of psxRegs. */
	{
		u32 *gate, *call, *call2, *disp;
		s32 nev = (s32)((u32)&wos_next_event - (u32)&psxRegs);
		wos_stub_exit_back = (u32)ppcPtr;
		MTCTR(5);
		LWZ(0, OFFSET(&psxRegs, &psxRegs.cycle), 31);
		ADD(0, 0, 4);
		STW(0, OFFSET(&psxRegs, &psxRegs.cycle), 31);
		LIW(3, (u32)&wos_idle_on);
		LWZ(3, 0, 3);
		CMPWI(3, 0);
		BNE_L(call);
		B_L(gate);
		wos_stub_exit_gated = (u32)ppcPtr;
		MTCTR(5);
		LWZ(0, OFFSET(&psxRegs, &psxRegs.cycle), 31);
		ADD(0, 0, 4);
		STW(0, OFFSET(&psxRegs, &psxRegs.cycle), 31);
		B_DST(gate);
		if (nev >= -32768 && nev < 32768) {
			LWZ(4, nev, 31);
		} else {
			LIS(4, ((u32)&wos_next_event + 0x8000) >> 16);
			LWZ(4, (u32)&wos_next_event & 0xffff, 4);
		}
		INSTR = 0x7c840051;             /* subf. r4,r4,r0: cycle - next event */
		BGE_L(call2);
		CMPLWI(5, 0);
		BEQ_L(disp);
		BCTR();
		B_DST(call);
		B_DST(call2);
		MFLR(3);
		LWZ(3, 0, 3);
		STW(3, OFFSET(&psxRegs, &psxRegs.pc), 31);
		wos_pin_out();
		LIW(12, (u32)psxBranchTest);
		MTCTR(12);
		BCTRL();
		wos_pin_in();
		{
			s32 d = (s32)(wos_dispatch - (u32)ppcPtr);
			INSTR = 0x48000000 | (d & 0x3fffffc);       /* b wos_dispatch */
		}
		B_DST(disp);
		MFLR(3);
		LWZ(3, 0, 3);
		STW(3, OFFSET(&psxRegs, &psxRegs.pc), 31);
		{
			s32 d = (s32)(wos_dispatch - (u32)ppcPtr);
			INSTR = 0x48000000 | (d & 0x3fffffc);       /* b wos_dispatch */
		}
		wos_log("dynarec: exit stub, next event %s", nev >= -32768 && nev < 32768 ? "off r31" : "absolute");
	}
	wos_cache_flush_code((void *)start, (u32)ppcPtr - start);
}

/* A j/jal/branch block's end through the exit stub, when there is one.
 * SetEnv WSX_LINK 0: always through the dispatcher, as before. */
static int wos_link = -1;
static int wos_emit_block_exit(u32 branchPC, int backward, int cycles)
{
	if (!wos_stub_exit_gated || !wos_dispatch || wos_nogate || cycles > 0x7fff)
		return 0;
	if (wos_link < 0)
		wos_link = wos_env_int("WSX_LINK", 1);
	wos_pin_exit_flush();
	LI(4, cycles);
	if (wos_link && psxRecLUT[branchPC >> 16]) {
		u32 a = PC_REC(branchPC);
		LIS(5, (a + 0x8000) >> 16);
		LWZ(5, a & 0xffff, 5);
	} else {
		LI(5, 0);
	}
	{
		extern int wos_noidle;
		u32 t = backward && !wos_noidle ? wos_stub_exit_back : wos_stub_exit_gated;
		s32 d = (s32)(t - (u32)ppcPtr);
		INSTR = 0x48000001 | (d & 0x3fffffc);           /* bl the stub */
		INSTR = branchPC;                               /* its pc, data */
	}
	return 1;
}

static void wos_emit_branch_test(int backward)
{
	FlushAllHWReg();
	if (!wos_stub_bt) {
		CALLFunc((u32)psxBranchTest);
		return;
	}
	{
		extern int wos_noidle;
		/* the idle-loop finder needs the backward branches; without it
		 * they go behind the gate too */
		wos_emit_bl(wos_nogate ? wos_stub_bt : backward && !wos_noidle ? wos_stub_bt_back : wos_stub_bt_gated);
	}
}
#endif

static void Return()
{
#ifdef __WARPOS__
	wos_pin_exit_flush();
	if (wos_dispatch) {
		s32 d = (s32)(wos_dispatch - (u32)ppcPtr);
		INSTR = 0x48000000 | (d & 0x3fffffc);   /* b wos_dispatch */
		return;
	}
	wos_pin_out();      /* back to execute() */
#else
	iFlushRegs(0);
	FlushAllHWReg();
#endif
	if (((u32)returnPC & 0x1fffffc) == (u32)returnPC) {
		BA((u32)returnPC);
	}
	else {
		LIW(0, (u32)returnPC);
		MTLR(0);
		BLR();
	}
}

static void iRet() {
    /* store cycle */
    count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
    ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);
    Return();
}

static int iLoadTest() {
	u32 tmp;

	// check for load delay
	tmp = psxRegs.code >> 26;
	switch (tmp) {
		case 0x10: // COP0
			switch (_Rs_) {
				case 0x00: // MFC0
				case 0x02: // CFC0
					return 1;
			}
			break;
		case 0x12: // COP2
			switch (_Funct_) {
				case 0x00:
					switch (_Rs_) {
						case 0x00: // MFC2
						case 0x02: // CFC2
							return 1;
					}
					break;
			}
			break;
		case 0x32: // LWC2
			return 1;
		default:
			if (tmp >= 0x20 && tmp <= 0x26) { // LB/LH/LWL/LW/LBU/LHU/LWR
				return 1;
			}
			break;
	}
	return 0;
}

#ifdef __WARPOS__
/* A load in a branch's delay slot goes through the interpreter
 * (psxDelayTest) only when the target's first instruction reads or writes
 * the loaded register: Tekken 3 has loads in the delay slots of hot loops,
 * and each took the C path, a branch test and a block exit (1.7% of a fight
 * frame in psxDelayTest alone). Loads outside delay slots never get the
 * delay either. SetEnv WSX_DELAYFAST 0: every such load as before. */
extern int psxTestLoadDelay(int reg, u32 tmp);
extern u32 intFakeFetch(u32 pc);
static int wos_delayfast = -1;
static int wos_delay_hazard(u32 target)
{
	if (wos_delayfast < 0)
		wos_delayfast = wos_env_int("WSX_DELAYFAST", 1);
	if (!wos_delayfast)
		return 1;
	if ((psxRegs.code >> 26) == 0x32)       /* LWC2: no GPR is loaded */
		return 0;
	return psxTestLoadDelay(_Rt_, intFakeFetch(target)) != 0;
}
#define WOS_DELAY_HAZARD(t) wos_delay_hazard(t)
#else
#define WOS_DELAY_HAZARD(t) 1
#endif

/* set a pending branch */
static void SetBranch() {
	int treg;
	branch = 1;
	psxRegs.code = PSXMu32(pc);
	pc+=4;

	if (iLoadTest() == 1) {
		iFlushRegs(0);
		LIW(0, psxRegs.code);
		STW(0, OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
		/* store cycle */
		count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
		ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);

		treg = GetHWRegSpecial(TARGET);
		MR(PutHWRegSpecial(ARG2), treg);
		DisposeHWReg(GetHWRegFromCPUReg(treg));
		LIW(PutHWRegSpecial(ARG1), _Rt_);
                LIW(GetHWRegSpecial(PSXPC), pc);
		FlushAllHWReg();
		CALLFunc((u32)psxDelayTest);

		Return();
		return;
	}

	recBSC[psxRegs.code>>26]();

	iFlushRegs(0);
	treg = GetHWRegSpecial(TARGET);
	MR(PutHWRegSpecial(PSXPC), GetHWRegSpecial(TARGET)); // FIXME: this line should not be needed
	DisposeHWReg(GetHWRegFromCPUReg(treg));
	FlushAllHWReg();

	count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
        ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);
#ifdef __WARPOS__
	wos_emit_branch_test(0);
#else
	FlushAllHWReg();
	CALLFunc((u32)psxBranchTest);
#endif

	// TODO: don't return if target is compiled
	Return();
}

static void iJump(u32 branchPC) {
	u32 *b1, *b2;
	branch = 1;
	psxRegs.code = PSXMu32(pc);
	pc+=4;

	if (iLoadTest() == 1 && WOS_DELAY_HAZARD(branchPC)) {
		iFlushRegs(0);
		LIW(0, psxRegs.code);
		STW(0, OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
		/* store cycle */
		count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
		ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);

		LIW(PutHWRegSpecial(ARG2), branchPC);
		LIW(PutHWRegSpecial(ARG1), _Rt_);
		LIW(GetHWRegSpecial(PSXPC), pc);
		FlushAllHWReg();
		CALLFunc((u32)psxDelayTest);

		Return();
		return;
	}

	recBSC[psxRegs.code>>26]();

	iFlushRegs(branchPC);
#ifdef __WARPOS__
	count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
	if (wos_emit_block_exit(branchPC, branchPC < pc, count))
		return;
#endif
	LIW(PutHWRegSpecial(PSXPC), branchPC);
	FlushAllHWReg();

	count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
        //if (/*psxRegs.code == 0 &&*/ count == 2 && branchPC == pcold) {
        //    LIW(PutHWRegSpecial(CYCLECOUNT), 0);
        //} else {
            ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);
        //}
#ifdef __WARPOS__
	wos_emit_branch_test(branchPC < pc);
#else
	FlushAllHWReg();
	CALLFunc((u32)psxBranchTest);
#endif

//	if (!Config.HLE && Config.PsxOut &&
//	    ((branchPC & 0x1fffff) == 0xa0 ||
//	     (branchPC & 0x1fffff) == 0xb0 ||
//	     (branchPC & 0x1fffff) == 0xc0))
//	  CALLFunc((u32)psxJumpTest);

	// always return for now...
	//Return();

#ifdef __WARPOS__
	/* the dispatcher finds the next block (the inline check cost ~10
	 * instructions of code a block end) */
	if (wos_dispatch) {
		(void)b1; (void)b2;
		Return();
		return;
	}
#endif
	// maybe just happened an interruption, check so
	LIW(0, branchPC);
	CMPLW(GetHWRegSpecial(PSXPC), 0);
	BNE_L(b1);

	LIW(3, PC_REC(branchPC));
	LWZ(3, 0, 3);
	CMPLWI(3, 0);
	BNE_L(b2);

	B_DST(b1);
	Return();

	// next bit is already compiled - jump right to it
	B_DST(b2);
	MTCTR(3);
	BCTR();
}

static void iBranch(u32 branchPC, int savectx) {
	HWRegister HWRegistersS[NUM_HW_REGISTERS];
	iRegisters iRegsS[NUM_REGISTERS];
	int HWRegUseCountS = 0;
	u32 respold=0;
	u32 *b1, *b2;

	if (savectx) {
		respold = resp;
		memcpy(iRegsS, iRegs, sizeof(iRegs));
		memcpy(HWRegistersS, HWRegisters, sizeof(HWRegisters));
		HWRegUseCountS = HWRegUseCount;
	}

	branch = 1;
	psxRegs.code = PSXMu32(pc);

	// the delay test is only made when the branch is taken
	// savectx == 0 will mean that :)
	if (savectx == 0 && iLoadTest() == 1 && WOS_DELAY_HAZARD(branchPC)) {
		iFlushRegs(0);
		LIW(0, psxRegs.code);
		STW(0, OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
		/* store cycle */
		count = (idlecyclecount + ((pc+4) - pcold) / 4) * cycleMult / 100;
		ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);

		LIW(PutHWRegSpecial(ARG2), branchPC);
		LIW(PutHWRegSpecial(ARG1), _Rt_);
                LIW(GetHWRegSpecial(PSXPC), pc);
		FlushAllHWReg();
		CALLFunc((u32)psxDelayTest);

		Return();
		return;
	}

	pc+= 4;
	recBSC[psxRegs.code>>26]();

	iFlushRegs(branchPC);
#ifdef __WARPOS__
	count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
	if (wos_emit_block_exit(branchPC, branchPC < pc, count)) {
		pc -= 4;
		if (savectx) {
			resp = respold;
			memcpy(iRegs, iRegsS, sizeof(iRegs));
			memcpy(HWRegisters, HWRegistersS, sizeof(HWRegisters));
			HWRegUseCount = HWRegUseCountS;
		}
		return;
	}
#endif
	LIW(PutHWRegSpecial(PSXPC), branchPC);
	FlushAllHWReg();

	/* store cycle */
	count = (idlecyclecount + (pc - pcold) / 4) * cycleMult / 100;
        //if (/*psxRegs.code == 0 &&*/ count == 2 && branchPC == pcold) {
        //    LIW(PutHWRegSpecial(CYCLECOUNT), 0);
        //} else {
            ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);
        //}
#ifdef __WARPOS__
	wos_emit_branch_test(branchPC < pc);
#else
	FlushAllHWReg();
	CALLFunc((u32)psxBranchTest);
#endif

	// always return for now...
	//Return();

#ifdef __WARPOS__
	if (wos_dispatch) {
		(void)b1; (void)b2;
		Return();
	} else {
#endif
	LIW(0, branchPC);
	CMPLW(GetHWRegSpecial(PSXPC), 0);
	BNE_L(b1);

	LIW(3, PC_REC(branchPC));
	LWZ(3, 0, 3);
	CMPLWI(3, 0);
	BNE_L(b2);

	B_DST(b1);
	Return();

	B_DST(b2);
	MTCTR(3);
	BCTR();
#ifdef __WARPOS__
	}
#endif

	// maybe just happened an interruption, check so
/*	CMP32ItoM((u32)&psxRegs.pc, branchPC);
	j8Ptr[1] = JE8(0);
	RET();

	x86SetJ8(j8Ptr[1]);
	MOV32MtoR(EAX, PC_REC(branchPC));
	TEST32RtoR(EAX, EAX);
	j8Ptr[2] = JNE8(0);
	RET();

	x86SetJ8(j8Ptr[2]);
	JMP32R(EAX);*/

	pc-= 4;
	if (savectx) {
		resp = respold;
		memcpy(iRegs, iRegsS, sizeof(iRegs));
		memcpy(HWRegisters, HWRegistersS, sizeof(HWRegisters));
		HWRegUseCount = HWRegUseCountS;
	}
}


void iDumpRegs() {
	int i, j;

	printf("%08x %08x\n", (unsigned int)psxRegs.pc, (unsigned int)psxRegs.cycle);
	for (i=0; i<4; i++) {
		for (j=0; j<8; j++)
			printf("%08x ", (unsigned int)(psxRegs.GPR.r[j*i]));
		printf("\n");
	}
}

void iDumpBlock(char *ptr) {
/*	FILE *f;
	u32 i;

	SysPrintf("dump1 %x:%x, %x\n", psxRegs.pc, pc, psxCurrentCycle);

	for (i = psxRegs.pc; i < pc; i+=4)
		SysPrintf("%s\n", disR3000AF(PSXMu32(i), i));

	fflush(stdout);
	f = fopen("dump1", "w");
	fwrite(ptr, 1, (u32)x86Ptr - (u32)ptr, f);
	fclose(f);
	system("ndisasmw -u dump1");
	fflush(stdout);*/
}

#define REC_FUNC(f) \
void psx##f(); \
static void rec##f() { \
	iFlushRegs(0); \
	LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code); \
	STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS)); \
	LIW(PutHWRegSpecial(PSXPC), (u32)pc); \
	FlushAllHWReg(); \
	CALLFunc((u32)psx##f); \
/*	branch = 2; */\
}

#define REC_SYS(f) \
void psx##f(); \
static void rec##f() { \
	iFlushRegs(0); \
        LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code); \
        STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS)); \
        LIW(PutHWRegSpecial(PSXPC), (u32)pc); \
        FlushAllHWReg(); \
	CALLFunc((u32)psx##f); \
	branch = 2; \
	iRet(); \
}

#define REC_BRANCH(f) \
void psx##f(); \
static void rec##f() { \
	iFlushRegs(0); \
        LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code); \
        STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS)); \
        LIW(PutHWRegSpecial(PSXPC), (u32)pc); \
        FlushAllHWReg(); \
	CALLFunc((u32)psx##f); \
	branch = 2; \
	iRet(); \
}

#if defined(__WARPOS__) && defined(WOS_PROFCPU)
#define WOS_GTE_WRAP(f) \
static u32 wos_gtec_##f[2]; \
static void wos_gtet_##f(struct psxCP2Regs *r) { u32 t0 = wos_tb_lo(), dt; WOS_PMC_T0; gte##f(r); dt = wos_tb_lo() - t0; \
	WOS_PMC_ADD(WOS_PROF_GTE); wos_prof_ticks[WOS_PROF_GTE] += dt; wos_gte_ops++; wos_gtec_##f[0] += dt; wos_gtec_##f[1]++; }
#define WOS_GTE_FN(f) wos_gtet_##f
#else
#define WOS_GTE_WRAP(f)
#define WOS_GTE_FN(f) gte##f
#endif

#define CP2_FUNC(f) \
void gte##f(); \
WOS_GTE_WRAP(f) \
static void rec##f() { \
	if (pc < cop2readypc) idlecyclecount += ((cop2readypc - pc)>>2); \
	iFlushRegs(0); \
	LIW(0, (u32)psxRegs.code); \
	STW(0, OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS)); \
	LIW(PutHWRegSpecial(ARG1), (struct psxCP2Regs *)&psxRegs.CP2D); \
	FlushAllHWReg(); \
	CALLFunc ((u32)WOS_GTE_FN(f)); \
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2); \
}

/* The GTE operations themselves read and write only psxRegs.CP2 (and the
 * opcode): the PSX registers may stay in r14-r31, only the volatile r0-r12
 * are given up around the call (a full flush cost every GTE operation a
 * store of each dirty register and a reload after). The moves above still
 * flush: their C versions read GPRs or memory. */
#ifdef __WARPOS__
#define WOS_GTE_FLUSH() do { } while (0)
#define CP2_FUNCX(f) \
void gte##f(); \
WOS_GTE_WRAP(f) \
static void rec##f() { \
	if (pc < cop2readypc) idlecyclecount += ((cop2readypc - pc)>>2); \
	InvalidateCPURegs(); \
	LIW(0, (u32)psxRegs.code); \
	STW(0, OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS)); \
	LIW(3, (u32)&psxRegs.CP2D); \
	wos_call_raw((u32)WOS_GTE_FN(f)); \
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2); \
}
#else
#define WOS_GTE_FLUSH() iFlushRegs(0)
#define CP2_FUNCX CP2_FUNC
#endif

#define CP2_FUNCNC(f) \
void gte##f(); \
WOS_GTE_WRAP(f) \
static void rec##f() { \
	if (pc < cop2readypc) idlecyclecount += ((cop2readypc - pc)>>2); \
	WOS_GTE_FLUSH(); \
	InvalidateCPURegs(); \
	/*LWZ(PutHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.gteCycle), GetHWRegSpecial(PSXREGS));*/ \
	/*ADDI(0, GetHWRegSpecial(ARG1), (u32)(psxCP2time[_fFunct_(psxRegs.code)]<<2));*/ \
	/*STW(0, OFFSET(&psxRegs, &psxRegs.gteCycle), GetHWRegSpecial(PSXREGS));*/ \
	/*ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), (u32)(psxCP2time[_fFunct_(psxRegs.code)]<<2));*/ \
	LIW(PutHWRegSpecial(ARG1), (struct psxCP2Regs *)&psxRegs.CP2D); \
	CALLFunc ((u32)WOS_GTE_FN(f)); \
/*	branch = 2; */\
	cop2readypc = pc + psxCP2time[_fFunct_(psxRegs.code)]; \
}

/*
 * Keep the lighter CP2_FUNCNC call path, but publish the instruction word for
 * GTE operations whose C implementations inspect opcode modifiers (SF/LM).
 * Both call C, so the volatile registers (r0-r12) are given up first: a
 * special such as the branch target held there came back clobbered, and
 * Tekken 3 died loading a fight.
 */
#define CP2_FUNCNC_OP(f) \
void gte##f(); \
WOS_GTE_WRAP(f) \
static void rec##f() { \
	if (pc < cop2readypc) idlecyclecount += ((cop2readypc - pc)>>2); \
	WOS_GTE_FLUSH(); \
	InvalidateCPURegs(); \
	LIW(0, (u32)psxRegs.code); \
	STW(0, OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS)); \
	LIW(PutHWRegSpecial(ARG1), (struct psxCP2Regs *)&psxRegs.CP2D); \
	CALLFunc ((u32)WOS_GTE_FN(f)); \
	cop2readypc = pc + psxCP2time[_fFunct_(psxRegs.code)]; \
}

#define gteop (psxRegs.code & 0x1ffffff)
#define GTE_SF(op) ((op >> 19) & 1)
#define GTE_MX(op) ((op >> 17) & 3)
#define GTE_V(op) ((op >> 15) & 3)
#define GTE_CV(op) ((op >> 13) & 3)
#define GTE_LM(op) ((op >> 10) & 1)

void gteMVMVA_R1(psxCP2Regs *regs, s32 op);
void gteMVMVA_R2(psxCP2Regs *regs, s32 op);
void gteMVMVA_R3(psxCP2Regs *regs, s32 op);
void gteMVMVA_R4(psxCP2Regs *regs, s32 op);
void gteMVMVA_R5(psxCP2Regs *regs, s32 op);
void gteMVMVA_R6(psxCP2Regs *regs, s32 op);
void gteMVMVA_R7(psxCP2Regs *regs);

static void recMVMVA2() {
    if (pc < cop2readypc) idlecyclecount += ((cop2readypc - pc)>>2);
    LIW(PutHWRegSpecial(ARG1), (struct psxCP2Regs *)&psxRegs.CP2D);
    LIW(PutHWRegSpecial(ARG2), gteop);
    FlushAllHWReg();
    int shift = 12 * GTE_SF(gteop);
    int mx = GTE_MX(gteop);
    int v = GTE_V(gteop);
    int cv = GTE_CV(gteop);

    if (cv < 3) {
        if (mx < 3) {
            if (v < 3) {
                CALLFunc ((u32)gteMVMVA_R1);
            }
            else {
                CALLFunc ((u32)gteMVMVA_R2);
            }
        }
        else {
            if (shift == 12)
            {
                CALLFunc ((u32)gteMVMVA_R3);
            }
            else
            {
                CALLFunc ((u32)gteMVMVA_R4);
            }
        }
    }
    else {
        if (mx < 3) {
            if (v < 3) {
                CALLFunc ((u32)gteMVMVA_R5);
            }
            else {
                CALLFunc ((u32)gteMVMVA_R6);
            }
        }
        else {
            CALLFunc ((u32)gteMVMVA_R7);
        }
    }

    cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}

#ifdef __WARPOS__
char *wos_recmem_base;
u32 wos_recmem_size;
/* every translated block's (PSX pc, host code) for the [pcprof] dump;
 * returns how many were stored */
int wos_rec_blockmap(u32 *out, int max)
{
	int i, n = 0;
	for (i = 0; i < 0x200000 / 4 && n < max; i++) {
		u32 h = ((u32 *)recRAM)[i];
		if (h) { out[2 * n] = 0x80000000u | (i << 2); out[2 * n + 1] = h; n++; }
	}
	for (i = 0; i < 0x80000 / 4 && n < max; i++) {
		u32 h = ((u32 *)recROM)[i];
		if (h) { out[2 * n] = 0xbfc00000u | (i << 2); out[2 * n + 1] = h; n++; }
	}
	return n;
}
#endif
static int allocMem() {
	int i;

#ifdef __WARPOS__
	if (!recMem)
		recMem = (char *)wos_alloc_ppc(RECMEM_SIZE);
	wos_recmem_base = recMem;
	wos_recmem_size = RECMEM_SIZE;
	/* recRAM - psxM a multiple of 64 KB: a store's translation slot is then
	 * one addis off r30 (psxM) away (wos_fast_write) */
	if (!recRAM) {
		char *p = (char *)wos_alloc_ppc(0x200000 + 0x080000 + 0x10000);
		if (p)
			p += ((u32)psxM - (u32)p) & 0xffff;
		recRAM = p;
	}
	if (!recMem || !recRAM) {
		wos_log("dynarec: no memory for the code buffer (%d KB)", (RECMEM_SIZE + 0x280000) >> 10);
		return -1;
	}
	recROM = recRAM + 0x200000;
#endif

	for (i=0; i<0x80; i++) psxRecLUT[i + 0x0000] = (u32)&recRAM[(i & 0x1f) << 16];
	memcpy(psxRecLUT + 0x8000, psxRecLUT, 0x80 * 4);
	memcpy(psxRecLUT + 0xa000, psxRecLUT, 0x80 * 4);

	for (i=0; i<0x08; i++) psxRecLUT[i + 0xbfc0] = (u32)&recROM[i << 16];

	return 0;
}

static int recInit() {
	return allocMem();
}

#if defined(__WARPOS__) && defined(WOS_PROFCPU)
extern int wos_bprof_n;
#endif
#ifdef __WARPOS__
static void wos_emit_mem_stubs(void);
static void wos_emit_bt_stubs(void);
#endif
static void recReset() {
	psxRegs.ICache_valid = FALSE;

	memset(recRAM, 0, 0x200000);
	memset(recROM, 0, 0x080000);

	ppcInit();
	ppcSetPtr((u32 *)recMem);
#if defined(__WARPOS__) && defined(WOS_PROFCPU)
	wos_bprof_n = 0;
#endif
#ifdef __WARPOS__
	wos_pin_setup();
	/* execute() starts translated code here when registers are pinned:
	 * they come out of psxRegs, then the block (wos_entry_to) */
	wos_entry_stub = (u32)ppcPtr;
	wos_pin_in();
	LIS(12, ((u32)&wos_entry_to + 0x8000) >> 16);
	LWZ(12, (u32)&wos_entry_to & 0xffff, 12);
	MTCTR(12);
	BCTR();
	wos_cache_flush_code((void *)wos_entry_stub, (u32)ppcPtr - wos_entry_stub);
	wos_emit_dispatch();
	wos_emit_mem_stubs();
	wos_emit_bt_stubs();
#endif

	branch = 0;
	memset(iRegs, 0, sizeof(iRegs));
	iRegs[0].state = ST_CONST;
	iRegs[0].k     = 0;
}

static void recNotify(enum R3000Anote note, void *data) {
	switch (note) {
	case R3000ACPU_NOTIFY_BEFORE_SAVE:
		break;
	case R3000ACPU_NOTIFY_AFTER_LOAD:
		psxRegs.ICache_valid = FALSE;
		break;
	case R3000ACPU_NOTIFY_CACHE_ISOLATED:
		psxRegs.ICache_valid = FALSE;
		#ifdef DISP_DEBUG
		sprintf(txtbuffer, "recNotify Clear Cache ");
		DEBUG_print(txtbuffer, DBG_CORE2);
		#endif // DISP_DEBUG

		break;
	case R3000ACPU_NOTIFY_CACHE_UNISOLATED:
		break;
	}
}

static void recApplyConfig() {
    /* The interpreter runs a load in a branch delay slot (psxDelayTest),
     * and its addCycle asserts a step: abort() ended Tekken 3 loading a
     * fight. Its cycles count at the dynarec's rate. */
    psxRegs.subCycleStep = 0x10000 * cycleMult / 100;
    // For the old dynamic compilation core, use fixed Cycles (CYCLE_MULT_DEFAULT)
    // and multipliers_override hack is applied to the timer 2
    //cycleMult = Config.cycle_multiplier_override && Config.cycle_multiplier == CYCLE_MULT_DEFAULT
    //    ? Config.cycle_multiplier_override : CYCLE_MULT_DEFAULT;
}

static void recShutdown() {
	ppcShutdown();
}

#if defined(__WARPOS__) && defined(WOS_CRUMBS)
/* the last blocks run, for the log when the pc goes bad */
static u32 wos_block_ring[32], wos_block_n;
#endif

static void recError() {
#ifdef __WARPOS__
	{
		int i;
		extern void wos_log_flush(void);
		wos_log("[rec] no code at pc %08lx (ra %08lx, sp %08lx, cycle %08lx)",
		        (unsigned long)psxRegs.pc, (unsigned long)psxRegs.GPR.n.ra,
		        (unsigned long)psxRegs.GPR.n.sp, (unsigned long)psxRegs.cycle);
#ifdef WOS_CRUMBS
		for (i = 0; i < 32; i += 8) {
			u32 *r = wos_block_ring, n = wos_block_n + i;
			wos_log("[rec] blocks before: %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx",
			        (unsigned long)r[n & 31], (unsigned long)r[(n + 1) & 31], (unsigned long)r[(n + 2) & 31],
			        (unsigned long)r[(n + 3) & 31], (unsigned long)r[(n + 4) & 31], (unsigned long)r[(n + 5) & 31],
			        (unsigned long)r[(n + 6) & 31], (unsigned long)r[(n + 7) & 31]);
		}
#endif
		wos_log_flush();
	}
#endif
	SysReset();
	ClosePlugins();
	SysMessage("Unrecoverable error while running recompiler\n");
	SysRunGui();
}

#ifdef __WARPOS__
u32 wos_rec_blocks, wos_rec_flushes, wos_gte_ops;
#endif
#if defined(__WARPOS__) && defined(WOS_PROFCPU)
#define WOS_BPROF_N 32768
struct wos_bprof_e { u32 pc, n, size; } wos_bprof[WOS_BPROF_N];
int wos_bprof_n;
/* The blocks with the most host instructions run (runs x size), then reset. */
void wos_bprof_report(void)
{
	int top[12], k, i, j;
	for (k = 0; k < 12; k++) {
		int best = -1;
		for (i = 0; i < wos_bprof_n; i++) {
			for (j = 0; j < k && top[j] != i; j++)
				;
			if (j < k)
				continue;
			if (best < 0 || (u64)wos_bprof[i].n * wos_bprof[i].size > (u64)wos_bprof[best].n * wos_bprof[best].size)
				best = i;
		}
		top[k] = best;
	}
	{
		u64 total = 0;
		for (i = 0; i < wos_bprof_n; i++)
			total += (u64)wos_bprof[i].n * wos_bprof[i].size;
		wos_log("[bprof] %d blocks, %lu host instructions a frame", wos_bprof_n, (unsigned long)(total / 300));
	}
	for (k = 0; k < 12; k += 3) {
		wos_log("[bprof] %08lx %lu x %lu, %08lx %lu x %lu, %08lx %lu x %lu",
			(unsigned long)wos_bprof[top[k]].pc, (unsigned long)wos_bprof[top[k]].n / 300, (unsigned long)wos_bprof[top[k]].size,
			(unsigned long)wos_bprof[top[k+1]].pc, (unsigned long)wos_bprof[top[k+1]].n / 300, (unsigned long)wos_bprof[top[k+1]].size,
			(unsigned long)wos_bprof[top[k+2]].pc, (unsigned long)wos_bprof[top[k+2]].n / 300, (unsigned long)wos_bprof[top[k+2]].size);
	}
	for (i = 0; i < wos_bprof_n; i++)
		wos_bprof[i].n = 0;
}
#endif

__inline static void execute() {
	void (**recFunc)();
	char *p;

	p =	(char*)PC_REC(psxRegs.pc);
	if (unlikely(psxRegs.subCycleStep < 0x10000))     /* a save state from before */
		recApplyConfig();
	/*if (p != NULL)*/
	/*else { recError(); return; }*/

	if (unlikely(psxRegs.ICache_valid == FALSE)) { // Xenogears: fixes memory card access with original BIOS (0a_44_FlushCache issue)
		#ifdef DISP_DEBUG
		sprintf(txtbuffer, "execute Clear Cache2 ");
	    DEBUG_print(txtbuffer, DBG_GPU2);
		#endif // DISP_DEBUG
		//psxCpu->Clear(0x0, 0x20000);
		memset(recRAM, 0, 0x200000);
#ifdef __WARPOS__
		wos_rec_flushes++;
#endif
		recRecompile();
		p = (char*)PC_REC(psxRegs.pc);
		psxRegs.ICache_valid = TRUE;
	}
	else if (*p == 0) {
#ifdef __WARPOS__
		u32 t0 = wos_tb_lo();
		recRecompile();
		wos_prof_ticks[WOS_PROF_REC] += wos_tb_lo() - t0;
		wos_rec_blocks++;
#else
		recRecompile();
#endif
		#ifdef DISP_DEBUG
		if (psxRegs.ICache_valid == FALSE)
		{
			sprintf(txtbuffer, "execute Clear Cache1 ");
		    DEBUG_print(txtbuffer, DBG_GPU3);
		}
		#endif // DISP_DEBUG
	}
	recFunc = (void (**)()) (u32)p;
#if defined(__WARPOS__) && defined(WOS_CRUMBS)
	wos_block_ring[wos_block_n++ & 31] = psxRegs.pc;
#endif

#ifdef __WARPOS__
	/* r30 (PSXMEM, only the #if 0 paths used it as &psxM) holds the RAM
	 * itself: the inline accesses use it as their base */
	if (wos_pin_n > 0) {
		wos_entry_to = (u32)*recFunc;
		recRun((void (*)())wos_entry_stub, (u32)&psxRegs, (u32)psxM);
	} else
		recRun(*recFunc, (u32)&psxRegs, (u32)psxM);
#else
	recRun(*recFunc, (u32)&psxRegs, (u32)&psxM);
#endif
}

static void recExecute() {

    recRecompileInit();

    while(!stop) execute();
}

static void recExecuteBlock(enum blockExecCaller caller) {
    recRecompileInit();

    execute();
}

static void recClear(u32 Addr, u32 Size) {
    memset((void*)PC_REC(Addr), 0, Size * 4);
}

static void recNULL() {
//	SysMessage("recUNK: %8.8x\n", psxRegs.code);
}

/*********************************************************
* goes to opcodes tables...                              *
* Format:  table[something....]                          *
*********************************************************/

static void recSPECIAL() {
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	recSPC[_Funct_]();
}

static void recREGIMM() {
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	recREG[_Rt_]();
}

static void recCOP0() {
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	recCP0[_Rs_]();
}

//REC_SYS(COP2);
static void recCOP2() {
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	recCP2[_Funct_]((struct psxCP2Regs *)&psxRegs.CP2D);
}

static void recBASIC(struct psxCP2Regs *regs) {
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	recCP2BSC[_Rs_](regs);
}

//end of Tables opcodes...

/* - Arithmetic with immediate operand - */
/*********************************************************
* Arithmetic with immediate operand                      *
* Format:  OP rt, rs, immediate                          *
*********************************************************/

//REC_FUNC(ADDIU);
static void recADDIU()  {
// Rt = Rs + Im
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rt_) return;

	if (IsConst(_Rs_)) {
		MapConst(_Rt_, iRegs[_Rs_].k + _Imm_);
	} else {
		if (_Imm_ == 0) {
			MapCopy(_Rt_, _Rs_);
		} else {
			ADDI(PutHWReg32(_Rt_), GetHWReg32(_Rs_), _Imm_);
		}
	}
}

//REC_FUNC(ADDI);
static void recADDI()  {
// Rt = Rs + Im
	recADDIU();
}

//REC_FUNC(SLTI);
//CR0:	SIGN      | POSITIVE | ZERO  | SOVERFLOW | SOVERFLOW | OVERFLOW | CARRY
static void recSLTI() {
// Rt = Rs < Im (signed)
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rt_) return;

	if (IsConst(_Rs_)) {
		MapConst(_Rt_, (s32)iRegs[_Rs_].k < _Imm_);
	} else {
		if (_Imm_ == 0) {
			SRWI(PutHWReg32(_Rt_), GetHWReg32(_Rs_), 31);
		} else {
			int reg;
			CMPWI(GetHWReg32(_Rs_), _Imm_);
			reg = PutHWReg32(_Rt_);
			LI(reg, 1);
			BLT(1);
			LI(reg, 0);
		}
	}
}

//REC_FUNC(SLTIU);
static void recSLTIU() {
// Rt = Rs < Im (unsigned)
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rt_) return;

	if (IsConst(_Rs_)) {
		MapConst(_Rt_, iRegs[_Rs_].k < (u32)_Imm_);
	} else {
		int reg;
		CMPLWI(GetHWReg32(_Rs_), (u32)_Imm_);
		reg = PutHWReg32(_Rt_);
		LI(reg, 1);
		BLT(1);
		LI(reg, 0);
	}
}

//REC_FUNC(ANDI);
static void recANDI() {
// Rt = Rs And Im
    if (!_Rt_) return;

    if (IsConst(_Rs_)) {
        MapConst(_Rt_, iRegs[_Rs_].k & _ImmU_);
    } else {
        ANDI_(PutHWReg32(_Rt_), GetHWReg32(_Rs_), _ImmU_);
    }
}

//REC_FUNC(ORI);
static void recORI() {
// Rt = Rs Or Im
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rt_) return;

	if (IsConst(_Rs_)) {
		MapConst(_Rt_, iRegs[_Rs_].k | _ImmU_);
	} else {
		if (_Imm_ == 0) {
			MapCopy(_Rt_, _Rs_);
		} else {
			ORI(PutHWReg32(_Rt_), GetHWReg32(_Rs_), _ImmU_);
		}
	}
}

//REC_FUNC(XORI);
static void recXORI() {
// Rt = Rs Xor Im
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rt_) return;

    if (IsConst(_Rs_)) {
        MapConst(_Rt_, iRegs[_Rs_].k ^ _ImmU_);
    } else {
        XORI(PutHWReg32(_Rt_), GetHWReg32(_Rs_), _ImmU_);
    }
}

//end of * Arithmetic with immediate operand

/*********************************************************
* Load higher 16 bits of the first word in GPR with imm  *
* Format:  OP rt, immediate                              *
*********************************************************/
//REC_FUNC(LUI);
static void recLUI()  {
// Rt = Imm << 16
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rt_) return;

#ifdef __WARPOS__
	/* lis into Rt's register: the old way flushed every mapped register
	 * (and with pinned ones a store and a reload of each) for one constant.
	 * SetEnv WSX_LUIMAP 0: as before. */
	{
		static int luimap = -1;
		if (luimap < 0)
			luimap = wos_env_int("WSX_LUIMAP", 1);
		if (luimap) {
			LIS(PutHWReg32(_Rt_), psxRegs.code & 0xffff);
			return;
		}
	}
#endif
    iFlushRegs(0);
    LIW(0, psxRegs.code);
    SLWI(0, 0, 16);
    STW(0, OFFSET(&psxRegs, &psxRegs.GPR.r[_Rt_]), GetHWRegSpecial(PSXREGS));
	//MapConst(_Rt_, psxRegs.code << 16);
}

//End of Load Higher .....

/* - Register arithmetic - */
/*********************************************************
* Register arithmetic                                    *
* Format:  OP rd, rs, rt                                 *
*********************************************************/
//REC_FUNC(ADDU);
static void recADDU() {
// Rd = Rs + Rt
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rd_) return;

	if (IsConst(_Rs_) && IsConst(_Rt_)) {
		MapConst(_Rd_, iRegs[_Rs_].k + iRegs[_Rt_].k);
	} else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
		if ((s32)(s16)iRegs[_Rs_].k == (s32)iRegs[_Rs_].k) {
			ADDI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), (s16)iRegs[_Rs_].k);
		} else if ((iRegs[_Rs_].k & 0xffff) == 0) {
			ADDIS(PutHWReg32(_Rd_), GetHWReg32(_Rt_), iRegs[_Rs_].k>>16);
		} else {
			ADD(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
	} else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
		if ((s32)(s16)iRegs[_Rt_].k == (s32)iRegs[_Rt_].k) {
			ADDI(PutHWReg32(_Rd_), GetHWReg32(_Rs_), (s16)iRegs[_Rt_].k);
		} else if ((iRegs[_Rt_].k & 0xffff) == 0) {
			ADDIS(PutHWReg32(_Rd_), GetHWReg32(_Rs_), iRegs[_Rt_].k>>16);
		} else {
			ADD(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
	} else {
		ADD(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
	}
}

//REC_FUNC(ADD);
static void recADD() {
// Rd = Rs + Rt
	recADDU();
}

//REC_FUNC(SUBU);
static void recSUBU() {
// Rd = Rs - Rt
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rs_].k - iRegs[_Rt_].k);
    } else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
        if ((s32)(s16)(-iRegs[_Rt_].k) == (s32)(-iRegs[_Rt_].k)) {
            ADDI(PutHWReg32(_Rd_), GetHWReg32(_Rs_), -iRegs[_Rt_].k);
        } else if (((-iRegs[_Rt_].k) & 0xffff) == 0) {
            ADDIS(PutHWReg32(_Rd_), GetHWReg32(_Rs_), (-iRegs[_Rt_].k)>>16);
        } else {
            SUB(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } else {
        SUB(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
    }
}

//REC_FUNC(SUB);
static void recSUB() {
// Rd = Rs - Rt
	recSUBU();
}

//REC_FUNC(AND);
static void recAND() {
// Rd = Rs And Rt
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rs_].k & iRegs[_Rt_].k);
    } else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
        // TODO: implement shifted (ANDIS) versions of these
        if ((iRegs[_Rs_].k & 0xffff) == iRegs[_Rs_].k) {
            ANDI_(PutHWReg32(_Rd_), GetHWReg32(_Rt_), iRegs[_Rs_].k);
        } else {
            AND(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
        if ((iRegs[_Rt_].k & 0xffff) == iRegs[_Rt_].k) {
            ANDI_(PutHWReg32(_Rd_), GetHWReg32(_Rs_), iRegs[_Rt_].k);
        } else {
            AND(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } else {
        AND(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
    }
}

//REC_FUNC(OR);
static void recOR() {
// Rd = Rs Or Rt
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rs_].k | iRegs[_Rt_].k);
    }
    else {
        if (_Rs_ == _Rt_) {
            MapCopy(_Rd_, _Rs_);
        }
        else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
            if ((iRegs[_Rs_].k & 0xffff) == iRegs[_Rs_].k) {
                ORI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), iRegs[_Rs_].k);
            } else {
                OR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
            }
        }
        else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
            if ((iRegs[_Rt_].k & 0xffff) == iRegs[_Rt_].k) {
                ORI(PutHWReg32(_Rd_), GetHWReg32(_Rs_), iRegs[_Rt_].k);
            } else {
                OR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
            }
        } else {
            OR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    }
}

//REC_FUNC(XOR);
static void recXOR() {
// Rd = Rs Xor Rt
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rs_].k ^ iRegs[_Rt_].k);
    } else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
        if ((iRegs[_Rs_].k & 0xffff) == iRegs[_Rs_].k) {
            XORI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), iRegs[_Rs_].k);
        } else {
            XOR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
        if ((iRegs[_Rt_].k & 0xffff) == iRegs[_Rt_].k) {
            XORI(PutHWReg32(_Rd_), GetHWReg32(_Rs_), iRegs[_Rt_].k);
        } else {
            XOR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } else {
        XOR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
    }
}

//REC_FUNC(NOR);
static void recNOR() {
// Rd = Rs Nor Rt
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, ~(iRegs[_Rs_].k | iRegs[_Rt_].k));
    } /*else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
        if ((iRegs[_Rs_].k & 0xffff) == iRegs[_Rs_].k) {
            NORI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), iRegs[_Rs_].k);
        } else {
            NOR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
        if ((iRegs[_Rt_].k & 0xffff) == iRegs[_Rt_].k) {
            NORI(PutHWReg32(_Rd_), GetHWReg32(_Rs_), iRegs[_Rt_].k);
        } else {
            NOR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        }
    } */else {
        NOR(PutHWReg32(_Rd_), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
    }
}

//REC_FUNC(SLT);
static void recSLT() {
// Rd = Rs < Rt (signed)
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, (s32)iRegs[_Rs_].k < (s32)iRegs[_Rt_].k);
    } else { // TODO: add immidiate cases
        int reg;
        CMPW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        reg = PutHWReg32(_Rd_);
        LI(reg, 1);
        BLT(1);
        LI(reg, 0);
    }
}

//REC_FUNC(SLTU);
static void recSLTU() {
// Rd = Rs < Rt (unsigned)
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rs_) && IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rs_].k < iRegs[_Rt_].k);
    } else { // TODO: add immidiate cases
//        SUBFC(PutHWReg32(_Rd_), GetHWReg32(_Rt_), GetHWReg32(_Rs_));
//        SUBFE(PutHWReg32(_Rd_), GetHWReg32(_Rd_), GetHWReg32(_Rd_));
//        NEG(PutHWReg32(_Rd_), GetHWReg32(_Rd_));
        int reg;
        CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
        reg = PutHWReg32(_Rd_);
        LI(reg, 1);
        BLT(1);
        LI(reg, 0);
    }
}

//End of * Register arithmetic

/* - mult/div & Register trap logic - */
/*********************************************************
* Register mult/div & Register trap logic                *
* Format:  OP rs, rt                                     *
*********************************************************/

int DoShift(u32 k)
{
	u32 i;
	for (i=0; i<30; i++) {
		if (k == (1ul << i))
			return i;
	}
	return -1;
}

//REC_FUNC(MULT);
void psxMULT();
// FIXME: doesn't work in GT - wrong way marker
static void recMULT() {
// Lo/Hi = Rs * Rt (signed)
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	s32 k; int r;
	int usehi, uselo;

	if ((IsConst(_Rs_) && iRegs[_Rs_].k == 0) ||
		(IsConst(_Rt_) && iRegs[_Rt_].k == 0)) {
		MapConst(REG_LO, 0);
		MapConst(REG_HI, 0);
		return;
	}

	if (IsConst(_Rs_) && IsConst(_Rt_)) {
		u64 res = (s64)((s64)(s32)iRegs[_Rs_].k * (s64)(s32)iRegs[_Rt_].k);
		MapConst(REG_LO, (res & 0xffffffff));
		MapConst(REG_HI, ((res >> 32) & 0xffffffff));
		return;
	}

	if (IsConst(_Rs_)) {
		k = (s32)iRegs[_Rs_].k;
		r = _Rt_;
	} else if (IsConst(_Rt_)) {
		k = (s32)iRegs[_Rt_].k;
		r = _Rs_;
	} else {
		r = -1;
		k = 0;
	}

	// FIXME: this should not be needed!!!
//	uselo = isPsxRegUsed(pc, REG_LO);
//	usehi = isPsxRegUsed(pc, REG_HI);
	uselo = 1; //isPsxRegUsed(pc, REG_LO);
	usehi = 1; //isPsxRegUsed(pc, REG_HI);


	if (r != -1) {
		int shift = DoShift(k);
		if (shift != -1) {
            if (Config.pR3000Fix == 3)
            {
                // Hot Wheels Turbo Racing auto fix
                iFlushRegs(0);
                LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
                STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
                LIW(PutHWRegSpecial(PSXPC), (u32)pc);
                FlushAllHWReg();
                CALLFunc((u32)psxMULT);
                return;
            }

			if (uselo) {
				SLWI(PutHWReg32(REG_LO), GetHWReg32(r), shift)
			}
			if (usehi) {
				SRAWI(PutHWReg32(REG_HI), GetHWReg32(r), 31-shift);
			}
		} else {
			//if ((s32)(s16)k == k) {
			//	MULLWI(PutHWReg32(REG_LO), GetHWReg32(r), k);
			//	MULHWI(PutHWReg32(REG_HI), GetHWReg32(r), k);
			//} else
			{
				if (uselo) {
					MULLW(PutHWReg32(REG_LO), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
				}
				if (usehi) {
					MULHW(PutHWReg32(REG_HI), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
				}
			}
		}
	} else {
		if (uselo) {
			MULLW(PutHWReg32(REG_LO), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
		if (usehi) {
			MULHW(PutHWReg32(REG_HI), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
	}
}

//REC_FUNC(MULTU);
static void recMULTU() {
// Lo/Hi = Rs * Rt (unsigned)
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	u32 k; int r;
	int usehi, uselo;

	if ((IsConst(_Rs_) && iRegs[_Rs_].k == 0) ||
		(IsConst(_Rt_) && iRegs[_Rt_].k == 0)) {
		MapConst(REG_LO, 0);
		MapConst(REG_HI, 0);
		return;
	}

	if (IsConst(_Rs_) && IsConst(_Rt_)) {
		u64 res = (u64)((u64)(u32)iRegs[_Rs_].k * (u64)(u32)iRegs[_Rt_].k);
		MapConst(REG_LO, (res & 0xffffffff));
		MapConst(REG_HI, ((res >> 32) & 0xffffffff));
		return;
	}

	if (IsConst(_Rs_)) {
		k = (s32)iRegs[_Rs_].k;
		r = _Rt_;
	} else if (IsConst(_Rt_)) {
		k = (s32)iRegs[_Rt_].k;
		r = _Rs_;
	} else {
		r = -1;
		k = 0;
	}

	//uselo = isPsxRegUsed(pc, REG_LO);
	//usehi = isPsxRegUsed(pc, REG_HI);
	uselo = 1;
	usehi = 1;

	if (r != -1) {
		int shift = DoShift(k);
		if (shift != -1) {
			if (uselo) {
				SLWI(PutHWReg32(REG_LO), GetHWReg32(r), shift);
			}
			if (usehi) {
				SRWI(PutHWReg32(REG_HI), GetHWReg32(r), 31-shift);
			}
		} else {
			{
				if (uselo) {
					MULLW(PutHWReg32(REG_LO), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
				}
				if (usehi) {
					MULHWU(PutHWReg32(REG_HI), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
				}
			}
		}
	} else {
		if (uselo) {
			MULLW(PutHWReg32(REG_LO), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
		if (usehi) {
			MULHWU(PutHWReg32(REG_HI), GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
	}
}

//REC_FUNC(DIV);
void psxDIV();
void psxDIVU();
static inline void recPsxDiv() {
	iFlushRegs(0);
	LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
	STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
	LIW(PutHWRegSpecial(PSXPC), (u32)pc);
	FlushAllHWReg();
	CALLFunc((u32)psxDIV);
}

static inline void recPsxDivU() {
	iFlushRegs(0);
	LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
	STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
	LIW(PutHWRegSpecial(PSXPC), (u32)pc);
	FlushAllHWReg();
	CALLFunc((u32)psxDIVU);
}

#define inlineDIVW_Comn() \
	    int rt = GetHWReg32(_Rt_); \
	    int rs = GetHWReg32(_Rs_); \
	    int getLo = GetHWReg32(REG_LO); \
	    int putLo = PutHWReg32(REG_LO); \
	    CMPWI(rt, 0); /* singed cmp */ \
	    BNE_L(bDiv); \
	    CMPWI(rs, 0); \
        BGE_L(bZero); \
 \
        LI(putLo, 1); \
        if (usehi) { \
            int putHi = PutHWReg32(REG_HI); \
	        MR(putHi, rs); \
	    } \
        B_L(bEnd); \
 \
        B_DST(bZero); \
	    LIW(putLo, 0xffffffff); \
	    if (usehi) { \
            int putHi = PutHWReg32(REG_HI); \
	        MR(putHi, rs); \
	    } \
	    B_L(bEnd2); \
 \
	    B_DST(bDiv); \
		DIVW(putLo, rs, rt); \

#define inlineDIVW_Const() { \
        inlineDIVW_Comn(); \
		if (usehi) { \
            int putHi = PutHWReg32(REG_HI); \
            int getHi = GetHWReg32(REG_HI); \
            if ((iRegs[_Rt_].k & 0x7fff) == iRegs[_Rt_].k) { \
                MULLI(putHi, getLo, iRegs[_Rt_].k); \
            } else { \
                MULLW(putHi, getLo, rt); \
            } \
            SUB(putHi, rs, getHi); \
        } \
 \
		B_DST(bEnd); \
		B_DST(bEnd2); \
} \

#define inlineDIVW_Normal() { \
        inlineDIVW_Comn(); \
		if (usehi) { \
            int putHi = PutHWReg32(REG_HI); \
            int getHi = GetHWReg32(REG_HI); \
			MULLW(putHi, getLo, rt); \
			SUB(putHi, rs, getHi); \
		} \
 \
		B_DST(bEnd); \
		B_DST(bEnd2); \
} \

//REC_FUNC(DIV);
static void recDIV() {
// Lo/Hi = Rs / Rt (signed)
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	int usehi;
	u32 *bDiv, *bEnd, *bEnd2, *bZero;

//	if (IsConst(_Rs_) && (s32)iRegs[_Rs_].k == 0) {
//		MapConst(REG_LO, 0);
//		MapConst(REG_HI, 0);
//		return;
//	}
//	if (IsConst(_Rt_) && IsConst(_Rs_)) {
//        if ((s32)iRegs[_Rt_].k == 0)
//        {
//            MapConst(REG_LO, (s32)iRegs[_Rs_].k  >= 0 ? 0xffffffff : 1);
//		    MapConst(REG_HI, (s32)iRegs[_Rs_].k);
//        }
//        else
//        {
//            MapConst(REG_LO, (s32)iRegs[_Rs_].k / (s32)iRegs[_Rt_].k);
//		    MapConst(REG_HI, (s32)iRegs[_Rs_].k % (s32)iRegs[_Rt_].k);
//        }
//		return;
//	}
	if (IsConst(_Rt_)) {
        if (IsConst(_Rs_))
        {
            if (_i32(iRegs[_Rt_].k) == 0)
            {
                MapConst(REG_LO, _i32(iRegs[_Rs_].k)  >= 0 ? 0xffffffff : 1);
                MapConst(REG_HI, _i32(iRegs[_Rs_].k));
            }
            else
            {
                if (_i32(iRegs[_Rs_].k) == 0) {
                    MapConst(REG_LO, 0);
                    MapConst(REG_HI, 0);
                }
                else
                {
                    MapConst(REG_LO, _i32(iRegs[_Rs_].k) / _i32(iRegs[_Rt_].k));
                    MapConst(REG_HI, _i32(iRegs[_Rs_].k) % _i32(iRegs[_Rt_].k));
                }
            }
            return;
        }
	}
    else if (IsConst(_Rs_) && _i32(iRegs[_Rs_].k) == 0) {
		MapConst(REG_LO, 0);
		MapConst(REG_HI, 0);
		return;
	}

	//usehi = isPsxRegUsed(pc, REG_HI);
	usehi = 1;

	if (IsConst(_Rt_)) {
		int shift = DoShift(iRegs[_Rt_].k);
		if (shift != -1) {
//			SRAWI(PutHWReg32(REG_LO), GetHWReg32(_Rs_), shift);
//			ADDZE(PutHWReg32(REG_LO), GetHWReg32(REG_LO));
//			if (usehi) {
//				RLWINM(PutHWReg32(REG_HI), GetHWReg32(_Rs_), 0, (31-shift), 31);
//			}
            recPsxDivU();
		} else if (iRegs[_Rt_].k == 3) {
			// http://the.wall.riscom.net/books/proc/ppc/cwg/code2.html
			LIS(PutHWReg32(REG_HI), 0x5555);
			ADDI(PutHWReg32(REG_HI), GetHWReg32(REG_HI), 0x5556);
			MULHW(PutHWReg32(REG_LO), GetHWReg32(REG_HI), GetHWReg32(_Rs_));
			SRWI(PutHWReg32(REG_HI), GetHWReg32(_Rs_), 31);
			ADD(PutHWReg32(REG_LO), GetHWReg32(REG_LO), GetHWReg32(REG_HI));
			if (usehi) {
				MULLI(PutHWReg32(REG_HI), GetHWReg32(REG_LO), 3);
				SUB(PutHWReg32(REG_HI), GetHWReg32(_Rs_), GetHWReg32(REG_HI));
			}
		} else {
			inlineDIVW_Const();
		}
	} else {
	    inlineDIVW_Normal();
	}
}

#define inlineDIVWU() { \
	    int rt = GetHWReg32(_Rt_); \
	    int rs = GetHWReg32(_Rs_); \
	    int getLo = GetHWReg32(REG_LO); \
	    int putLo = PutHWReg32(REG_LO); \
	    CMPLWI(rt, 0); /* unsinged cmp */ \
	    BNE_L(bDiv); \
 \
	    LIW(putLo, 0xffffffff); \
	    if (usehi) { \
            int putHi = PutHWReg32(REG_HI); \
	        MR(putHi, rs); \
	    } \
	    B_L(bEnd); \
 \
	    B_DST(bDiv); \
		DIVWU(putLo, rs, rt); \
		if (usehi) { \
            int putHi = PutHWReg32(REG_HI); \
            int getHi = GetHWReg32(REG_HI); \
			MULLW(putHi, rt, getLo); \
			SUB(putHi, rs, getHi); \
		} \
 \
		B_DST(bEnd); \
} \

//REC_FUNC(DIVU);
static void recDIVU() {
// Lo/Hi = Rs / Rt (unsigned)
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	int usehi;
	u32 *bDiv, *bEnd;

//	if (IsConst(_Rs_) && iRegs[_Rs_].k == 0) {
//		MapConst(REG_LO, 0);
//		MapConst(REG_HI, 0);
//		return;
//	}
//	if (IsConst(_Rt_) && IsConst(_Rs_)) {
//        if ((u32)iRegs[_Rt_].k == 0)
//        {
//            MapConst(REG_LO, 0xffffffff);
//		    MapConst(REG_HI, (u32)iRegs[_Rs_].k);
//        }
//        else
//        {
//            MapConst(REG_LO, (u32)iRegs[_Rs_].k / (u32)iRegs[_Rt_].k);
//		    MapConst(REG_HI, (u32)iRegs[_Rs_].k % (u32)iRegs[_Rt_].k);
//        }
//		return;
//	}
    if (IsConst(_Rt_)) {
        if (IsConst(_Rs_))
        {
            if ((u32)iRegs[_Rt_].k == 0)
            {
                MapConst(REG_LO, 0xffffffff);
                MapConst(REG_HI, _i32(iRegs[_Rs_].k));
            }
            else
            {
                if (iRegs[_Rs_].k == 0) {
                    MapConst(REG_LO, 0);
                    MapConst(REG_HI, 0);
                }
                else
                {
                    MapConst(REG_LO, (u32)iRegs[_Rs_].k / (u32)iRegs[_Rt_].k);
                    MapConst(REG_HI, (u32)iRegs[_Rs_].k % (u32)iRegs[_Rt_].k);
                }
            }
            return;
        }
	}
    else if (IsConst(_Rs_) && iRegs[_Rs_].k == 0) {
		MapConst(REG_LO, 0);
		MapConst(REG_HI, 0);
		return;
	}

	//usehi = isPsxRegUsed(pc, REG_HI);
	usehi = 1;

	if (IsConst(_Rt_)) {
		int shift = DoShift(iRegs[_Rt_].k);
		if (shift != -1) {
//			SRWI(PutHWReg32(REG_LO), GetHWReg32(_Rs_), shift);
//			if (usehi) {
//				RLWINM(PutHWReg32(REG_HI), GetHWReg32(_Rs_), 0, (31-shift), 31);
//			}
            recPsxDivU();
		} else {
			inlineDIVWU();
		}
	} else {
	    inlineDIVWU();
	}
}

//End of * Register mult/div & Register trap logic

/* - memory access - */

#ifdef __WARPOS__
static void wos_mem_prepare(void);
static int wos_wr_direct(void);
static int wos_wr_src = 4;      /* the register a fast store stores from */
#endif

static void preMemRead()
{
	int rs;

	ReserveArgs(1);
	if (_Rs_ != _Rt_) {
		DisposeHWReg(iRegs[_Rt_].reg);
	}
	rs = GetHWReg32(_Rs_);
	if (rs != 3 || _Imm_ != 0) {
		ADDI(PutHWRegSpecial(ARG1), rs, _Imm_);
	}
	if (_Rs_ == _Rt_) {
		DisposeHWReg(iRegs[_Rt_].reg);
	}
#ifdef __WARPOS__
	wos_mem_prepare();
#else
	InvalidateCPURegs();
#endif
	//FlushAllHWReg();
}

static void preMemWrite(int size)
{
	int rs;

	ReserveArgs(2);
	rs = GetHWReg32(_Rs_);
	if (rs != 3 || _Imm_ != 0) {
		ADDI(PutHWRegSpecial(ARG1), rs, _Imm_);
	}
//	if (size == 1) {
//		RLWINM(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_), 0, 24, 31);
//		//ANDI_(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_), 0xff);
//	} else if (size == 2) {
//		RLWINM(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_), 0, 16, 31);
//		//ANDI_(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_), 0xffff);
//	} else {
//		MR(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_));
//	}
#ifdef __WARPOS__
	{
		/* a fast store stores from Rt's own register; only its slow end
		 * (out of line) copies it to r4 for the C accessor */
		int rt = GetHWReg32(_Rt_);
		if (rt > 4 && rt != 11 && rt != 12 && wos_wr_direct())
			wos_wr_src = rt;
		else
			MR(PutHWRegSpecial(ARG2), rt);
	}
#else
    MR(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_));
#endif

#ifdef __WARPOS__
	wos_mem_prepare();
#else
	InvalidateCPURegs();
#endif
	//FlushAllHWReg();
}

/* Loads and stores to RAM in the translated code itself; the C accessor is
 * called only for the hardware page and unmapped ones. preMemRead/Write
 * have the address in r3 (and the value in r4) and nothing in r0-r12, so
 * r11/r12 are free and both paths leave the same registers. A store also
 * drops the translation of its word, as psxCpu->Clear does.
 * SetEnv WSX_FASTMEM 0: every access through C, as before. */
#ifdef __WARPOS__
static int wos_fastmem = -1;

static void wos_call_raw(u32 func)
{
	if ((func & 0x1fffffc) == func) {
		BLA(func);
	} else {
		LIW(0, func);
		MTCTR(0);
		BCTRL();
	}
}

/* The slow path of an inline access: the C accessor through wos_slowcall
 * (pasm.s), which keeps r5-r10. */
void wos_slowcall(void);
static void wos_call_slow(u32 func)
{
	LIW(12, func);
	wos_call_raw((u32)wos_slowcall);
}

/* Before an inline access: only the scratch registers (r11, r12) are
 * given up; the arguments are reserved, r5-r10 survive (wos_call_slow).
 * Through C as before when WSX_FASTMEM is 0. */
static int wos_fast_on(void);
static int wos_keepregs = -1;   /* SetEnv WSX_KEEPREGS 0: give up r0-r12 anyway */
static void wos_mem_prepare(void)
{
	if (wos_keepregs < 0)
		wos_keepregs = wos_env_int("WSX_KEEPREGS", 1);
	if (wos_fast_on() && wos_keepregs)
		FlushCPURegRange(11, 12);
	else
		InvalidateCPURegs();
}

static int wos_fast_on(void)
{
	if (wos_fastmem < 0)
		wos_fastmem = wos_env_int("WSX_FASTMEM", 1);
	return wos_fastmem;
}

/* page = (addr >> 16): r12 = its LUT entry, or a branch to slow1/slow2 */
#define WOS_FAST_PAGE(lut, slow1, slow2, dst) \
	RLWINM(12, 3, 16, 19, 31); \
	CMPLWI(12, 0x1f80); \
	BEQ_L(slow1); \
	RLWINM(12, 3, 18, 14, 29); \
	LIW(11, (u32)(lut)); \
	LWZX(dst, 11, 12); \
	CMPLWI(dst, 0); \
	BEQ_L(slow2);

/* The first 2 MB (no mirror, no hardware) inline: psxM + (addr & 0x1fffff).
 * Everything else -- the page table, the scratchpad, the C accessor with
 * r5-r10 kept -- is one shared stub per access kind (wos_emit_mem_stubs),
 * so a block carries ~8 instructions an access, not ~40: the code has to
 * fit the 7410's 32 KB instruction cache. The stubs take the address in
 * r3 (the value in r4), return a load in r3, and use r0, r11, r12, CTR. */
static u32 wos_stub_rd[3], wos_stub_wr[3];     /* [0] 8, [1] 16, [2] 32 bits */

static int stub_k(int size) { return size == 4 ? 2 : size == 2 ? 1 : 0; }

static void wos_emit_bl(u32 target)
{
	s32 d = (s32)(target - (u32)ppcPtr);
	INSTR = 0x48000001 | (d & 0x03fffffc);
}

static void stub_load(int size, int d, int base, int off)
{
	if (size == 4)
		LWBRX(d, base, off)
	else if (size == 2)
		LHBRX(d, base, off)
	else
		LBZX(d, base, off)
}

static void stub_store(int size, int s_, int base, int off)
{
	if (size == 4)
		STWBRX(s_, base, off)
	else if (size == 2)
		STHBRX(s_, base, off)
	else
		STBX(s_, base, off)
}

/* The C accessor with r5-r10 and the link kept: the end of a stub. */
static void stub_slow(u32 func)
{
	MFLR(0);
	STWU(1, -48, 1);
	STW(0, 52, 1);
	STW(5, 8, 1); STW(6, 12, 1); STW(7, 16, 1);
	STW(8, 20, 1); STW(9, 24, 1); STW(10, 28, 1);
	LIW(12, func);
	MTCTR(12);
	BCTRL();
	LWZ(5, 8, 1); LWZ(6, 12, 1); LWZ(7, 16, 1);
	LWZ(8, 20, 1); LWZ(9, 24, 1); LWZ(10, 28, 1);
	LWZ(0, 52, 1);
	MTLR(0);
	ADDI(1, 1, 48);
	BLR();
}

static void wos_emit_mem_stubs(void)
{
	static const u32 rd[3] = { (u32)psxMemRead8, (u32)psxMemRead16, (u32)psxMemRead32 };
	static const u32 wr[3] = { (u32)psxMemWrite8, (u32)psxMemWrite16, (u32)psxMemWrite32 };
	u32 start = (u32)ppcPtr;
	int k;

	for (k = 0; k < 3; k++) {
		int size = 1 << k;
		u32 *hw, *slow1, *slow2;

		/* a read */
		wos_stub_rd[k] = (u32)ppcPtr;
		RLWINM(12, 3, 16, 19, 31);
		CMPLWI(12, 0x1f80);
		BEQ_L(hw);
		RLWINM(12, 3, 18, 14, 29);
		LIW(11, (u32)psxMemRLUT);
		LWZX(12, 11, 12);
		CMPLWI(12, 0);
		BEQ_L(slow1);
		RLWINM(11, 3, 0, 16, 31);
		stub_load(size, 3, 12, 11);
		BLR();
		B_DST(hw);                      /* the scratchpad, below 0x400 */
		RLWINM(11, 3, 0, 16, 21);
		CMPLWI(11, 0);
		BNE_L(slow2);
		LIW(12, (u32)psxH);
		RLWINM(11, 3, 0, 22, 31);
		stub_load(size, 3, 12, 11);
		BLR();
		B_DST(slow1);
		B_DST(slow2);
		stub_slow(rd[k]);

		/* a write: the page table's RAM also drops the word's translation */
		wos_stub_wr[k] = (u32)ppcPtr;
		RLWINM(12, 3, 16, 19, 31);
		CMPLWI(12, 0x1f80);
		BEQ_L(hw);
		RLWINM(12, 3, 18, 14, 29);
		LIW(11, (u32)psxMemWLUT);
		LWZX(11, 11, 12);
		CMPLWI(11, 0);
		BEQ_L(slow1);
		RLWINM(0, 3, 0, 16, 31);
		stub_store(size, 4, 11, 0);
		LIW(11, (u32)psxRecLUT);
		LWZX(11, 11, 12);
		RLWINM(0, 3, 0, 16, 29);
		LI(12, 0);
		STWX(12, 11, 0);
		BLR();
		B_DST(hw);
		RLWINM(11, 3, 0, 16, 21);
		CMPLWI(11, 0);
		BNE_L(slow2);
		LIW(12, (u32)psxH);
		RLWINM(0, 3, 0, 22, 31);
		stub_store(size, 4, 12, 0);
		BLR();
		B_DST(slow1);
		B_DST(slow2);
		stub_slow(wr[k]);
	}
	wos_cache_flush_code((void *)start, (u32)ppcPtr - start);
}

/* The slow ends of inline accesses, emitted after the block's last
 * instruction (wos_emit_slow_paths): the fast path falls straight through,
 * with no taken branch over a call (2 instructions less in the hot code,
 * which the 7410's 32 KB instruction cache bounds). Each entry is the bne
 * to patch, where to come back and the stub to call. SetEnv WSX_OUTLINE 0:
 * inline as before. */
#define WOS_SLOW_MAX 256
static struct { u32 *bne; u32 *back; u32 stub; int dst, ext, src; } wos_slow[WOS_SLOW_MAX];
static int wos_slow_n, wos_outline = -1;

static int wos_slow_add(u32 *bne, u32 stub)
{
	if (wos_outline < 0)
		wos_outline = wos_env_int("WSX_OUTLINE", 1);
	if (!wos_outline || wos_slow_n >= WOS_SLOW_MAX)
		return 0;
	wos_slow[wos_slow_n].bne = bne;
	wos_slow[wos_slow_n].back = ppcPtr;
	wos_slow[wos_slow_n].stub = stub;
	wos_slow[wos_slow_n].dst = -1;
	wos_slow[wos_slow_n].ext = 0;
	wos_slow[wos_slow_n].src = -1;
	wos_slow_n++;
	return 1;
}

static void wos_emit_slow_paths(void)
{
	int i;
	for (i = 0; i < wos_slow_n; i++) {
		s32 d;
		B_DST(wos_slow[i].bne);
		if (wos_slow[i].src >= 0) {     /* a store from its own register */
			MR(4, wos_slow[i].src);
		}
		wos_emit_bl(wos_slow[i].stub);
		if (wos_slow[i].dst >= 0) {     /* a load into its own register */
			if (wos_slow[i].ext == 1) {
				EXTSB(wos_slow[i].dst, 3);
			} else if (wos_slow[i].ext == 2) {
				EXTSH(wos_slow[i].dst, 3);
			} else if (wos_slow[i].dst != 3) {
				MR(wos_slow[i].dst, 3);
			}
		}
		d = (s32)((u32)wos_slow[i].back - (u32)ppcPtr);
		INSTR = 0x48000000 | (d & 0x3fffffc);
	}
	wos_slow_n = 0;
}

static void wos_fast_read(int size, u32 func)
{
	u32 *notram, *done;
	(void)func;

	ReleaseArgs();
	RLWINM_(12, 3, 0, 3, 10);       /* addr & 0x1fe00000: not the first 2 MB */
	if (wos_outline != 0 && wos_slow_n < WOS_SLOW_MAX) {
		u32 *bne = ppcPtr;
		INSTR = 0x40820000;         /* bne -> the slow end, patched at the block's end */
		RLWINM(12, 3, 0, 11, 31);
		stub_load(size, 3, GetHWRegSpecial(PSXMEM), 12);   /* r30 = psxM */
		if (wos_slow_add(bne, wos_stub_rd[stub_k(size)]))
			return;
		/* off after all: the slow call inline, as below */
		B_L(done);
		*bne = *bne | (((s16)((u32)ppcPtr - (u32)bne)) & 0xfffc);
		wos_emit_bl(wos_stub_rd[stub_k(size)]);
		B_DST(done);
		return;
	}
	BNE_L(notram);
	RLWINM(12, 3, 0, 11, 31);
	stub_load(size, 3, GetHWRegSpecial(PSXMEM), 12);   /* r30 = psxM */
	B_L(done);
	B_DST(notram);
	wos_emit_bl(wos_stub_rd[stub_k(size)]);
	B_DST(done);
}

/* whether the next store takes the out-of-line fast path for sure (it may
 * then store from Rt's register, wos_wr_src) */
static int wos_wr_direct(void)
{
	if (wos_outline < 0)
		wos_outline = wos_env_int("WSX_OUTLINE", 1);
	return wos_fast_on() && wos_outline && psxMemWLUT[0x8000] && wos_slow_n < WOS_SLOW_MAX;
}

static void wos_fast_write(int size, u32 func)
{
	u32 *notram, *done, *bne;
	int src = wos_wr_src;
	(void)func;

	wos_wr_src = 4;
	ReleaseArgs();
	/* not while the cache is isolated (that empties the write table and
	 * flushes every translation): the stub then finds no page */
	if (!psxMemWLUT[0x8000]) {
		wos_emit_bl(wos_stub_wr[stub_k(size)]);
		return;
	}
	RLWINM_(12, 3, 0, 3, 10);
	bne = ppcPtr;
	INSTR = 0x40820000;
	RLWINM(12, 3, 0, 11, 31);
	stub_store(size, src, GetHWRegSpecial(PSXMEM), 12);
	/* the word's translation: recRAM + that (r12 is already the word's
	 * offset for a word store) */
	if (size != 4)
		RLWINM(12, 3, 0, 11, 29);
	if ((((u32)recRAM - (u32)psxM) & 0xffff) == 0) {
		ADDIS(11, GetHWRegSpecial(PSXMEM), ((u32)recRAM - (u32)psxM) >> 16);
	} else {
		LIW(11, (u32)recRAM);
	}
	LI(0, 0);
	STWX(0, 11, 12);
	if (wos_outline != 0 && wos_slow_add(bne, wos_stub_wr[stub_k(size)])) {
		wos_slow[wos_slow_n - 1].src = src != 4 ? src : -1;
		return;
	}
	B_L(done);
	notram = bne;
	B_DST(notram);
	wos_emit_bl(wos_stub_wr[stub_k(size)]);
	B_DST(done);
}

/* A load straight into Rt's register (ext: 0 zero-extended, 1 extsb,
 * 2 extsh); the slow end moves the C accessor's r3 there. The value then
 * needs no copy out of r3 when the next access takes r3 for its address
 * (a block of loads paid an mr each). 0: not done, the caller goes on as
 * before. */
static int wos_read_to(int size, int ext)
{
	int d;
	u32 *bne;

	if (!wos_fast_on() || !_Rt_ || wos_outline == 0 || wos_slow_n >= WOS_SLOW_MAX)
		return 0;
	if (wos_outline < 0)
		wos_outline = wos_env_int("WSX_OUTLINE", 1);
	if (!wos_outline)
		return 0;
	ReleaseArgs();
	d = PutHWReg32(_Rt_);
	RLWINM_(12, 3, 0, 3, 10);
	bne = ppcPtr;
	INSTR = 0x40820000;
	RLWINM(12, 3, 0, 11, 31);
	stub_load(size, d, GetHWRegSpecial(PSXMEM), 12);
	if (ext == 1) {
		EXTSB(d, d);
	} else if (ext == 2) {
		EXTSH(d, d);
	}
	wos_slow_add(bne, wos_stub_rd[stub_k(size)]);
	wos_slow[wos_slow_n - 1].dst = d;
	wos_slow[wos_slow_n - 1].ext = ext;
	return 1;
}

#define WOS_MEM_READ(size, func) do { if (wos_fast_on()) wos_fast_read(size, (u32)func); else CALLFunc((u32)func); } while (0)
#define WOS_MEM_WRITE(size, func) do { if (wos_fast_on()) wos_fast_write(size, (u32)func); else CALLFunc((u32)func); } while (0)
#else
#define WOS_MEM_READ(size, func) CALLFunc((u32)func)
#define WOS_MEM_WRITE(size, func) CALLFunc((u32)func)
#endif

/* GPU reads, counted: a loop that reads hardware is not idle (WarpOS/wos_idle.c). */
#ifdef __WARPOS__
extern unsigned int wos_hw_reads;
static u32 wos_gpu_read_status(void) { wos_hw_reads++; return gpuPtr->readStatus(); }
static u32 wos_gpu_read_data(void) { wos_hw_reads++; return gpuPtr->readData(); }
#else
#define wos_gpu_read_status gpuPtr->readStatus
#define wos_gpu_read_data gpuPtr->readData
#endif

//REC_FUNC(LB);
static void recLB() {
// Rt = mem[Rs + Im] (signed)

    /*if (IsConst(_Rs_)) {
        u32 addr = iRegs[_Rs_].k + _Imm_;
        int t = addr >> 16;

        if ((t & 0xfff0)  == 0xbfc0) {
            if (!_Rt_) return;
            // since bios is readonly it won't change
            MapConst(_Rt_, psxRs8(addr));
            return;
        }
        if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
            if (!_Rt_) return;

            LIW(PutHWReg32(_Rt_), (u32)&psxM[addr & 0x1fffff]);
            LBZ(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
            EXTSB(PutHWReg32(_Rt_), GetHWReg32(_Rt_));
            return;
        }
        if (t == 0x1f80 && addr < 0x1f801000) {
            if (!_Rt_) return;

            LIW(PutHWReg32(_Rt_), (u32)&psxH[addr & 0xfff]);
            LBZ(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
            EXTSB(PutHWReg32(_Rt_), GetHWReg32(_Rt_));
            return;
        }
    //	SysPrintf("unhandled r8 %x\n", addr);
    }*/

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	preMemRead();
	if (wos_read_to(1, 1)) return;
	WOS_MEM_READ(1, psxMemRead8);
	if (_Rt_) {
		EXTSB(PutHWReg32(_Rt_), GetHWRegSpecial(RETVAL));
		DisposeHWReg(GetSpecialIndexFromHWRegs(RETVAL));
	}
}

//REC_FUNC(LBU);
static void recLBU() {
// Rt = mem[Rs + Im] (unsigned)

    /*if (IsConst(_Rs_)) {
        u32 addr = iRegs[_Rs_].k + _Imm_;
        int t = addr >> 16;

        if ((t & 0xfff0)  == 0xbfc0) {
            if (!_Rt_) return;
            // since bios is readonly it won't change
            MapConst(_Rt_, psxRu8(addr));
            return;
        }
        if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
            if (!_Rt_) return;

            LIW(PutHWReg32(_Rt_), (u32)&psxM[addr & 0x1fffff]);
            LBZ(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
            return;
        }
        if (t == 0x1f80 && addr < 0x1f801000) {
            if (!_Rt_) return;

            LIW(PutHWReg32(_Rt_), (u32)&psxH[addr & 0xfff]);
            LBZ(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
            return;
        }
    //	SysPrintf("unhandled r8 %x\n", addr);
    }*/

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	preMemRead();
	if (wos_read_to(1, 0)) return;
	WOS_MEM_READ(1, psxMemRead8);

	if (_Rt_) {
		SetDstCPUReg(3);
		PutHWReg32(_Rt_);
	}
}

//REC_FUNC(LH);
static void recLH() {
// Rt = mem[Rs + Im] (signed)

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (IsConst(_Rs_)) {
		u32 addr = iRegs[_Rs_].k + _Imm_;
		int t = addr >> 16;

		if ((t & 0xfff0)  == 0xbfc0) {
			if (!_Rt_) return;
			// since bios is readonly it won't change
			MapConst(_Rt_, psxRs16(addr));
			return;
		}
		if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
			if (!_Rt_) return;

			LIW(PutHWReg32(_Rt_), (u32)&psxM[addr & 0x1fffff]);
			LHBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
			EXTSH(PutHWReg32(_Rt_), GetHWReg32(_Rt_));
			return;
		}
		if (t == 0x1f80 && addr < 0x1f801000) {
			if (!_Rt_) return;

			LIW(PutHWReg32(_Rt_), (u32)&psxH[addr & 0xfff]);
			LHBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
			EXTSH(PutHWReg32(_Rt_), GetHWReg32(_Rt_));
			return;
		}
	//	SysPrintf("unhandled r16 %x\n", addr);
	}

	preMemRead();
	if (wos_read_to(2, 2)) return;
	WOS_MEM_READ(2, psxMemRead16);
	if (_Rt_) {
		EXTSH(PutHWReg32(_Rt_), GetHWRegSpecial(RETVAL));
		DisposeHWReg(GetSpecialIndexFromHWRegs(RETVAL));
	}
}

//REC_FUNC(LHU);
static void recLHU() {
// Rt = mem[Rs + Im] (unsigned)

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (IsConst(_Rs_)) {
		u32 addr = iRegs[_Rs_].k + _Imm_;
		int t = addr >> 16;

		if ((t & 0xfff0) == 0xbfc0) {
			if (!_Rt_) return;
			// since bios is readonly it won't change
			MapConst(_Rt_, psxRu16(addr));
			return;
		}
		if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
			if (!_Rt_) return;

			LIW(PutHWReg32(_Rt_), (u32)&psxM[addr & 0x1fffff]);
			LHBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
			return;
		}
		if (t == 0x1f80 && addr < 0x1f801000) {
			if (!_Rt_) return;

			LIW(PutHWReg32(_Rt_), (u32)&psxH[addr & 0xfff]);
			LHBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
			return;
		}
		if (t == 0x1f80) {
			if (addr >= 0x1f801c00 && addr < 0x1f801e00) {
					if (!_Rt_) return;

					ReserveArgs(1);
					LIW(PutHWRegSpecial(ARG1), addr);
					DisposeHWReg(iRegs[_Rt_].reg);
					InvalidateCPURegs();
					CALLFunc((u32)SPU_readRegister);

					SetDstCPUReg(3);
					PutHWReg32(_Rt_);
					return;
			}
			switch (addr) {
					case 0x1f801100: case 0x1f801110: case 0x1f801120:
						if (!_Rt_) return;

						ReserveArgs(1);
						LIW(PutHWRegSpecial(ARG1), (addr >> 4) & 0x3);
						DisposeHWReg(iRegs[_Rt_].reg);
						InvalidateCPURegs();
						CALLFunc((u32)psxRcntRcount);

						SetDstCPUReg(3);
						PutHWReg32(_Rt_);
						return;

					case 0x1f801104: case 0x1f801114: case 0x1f801124:
						if (!_Rt_) return;

                        ReserveArgs(1);
                        LIW(PutHWRegSpecial(ARG1), (addr >> 4) & 0x3);
                        DisposeHWReg(iRegs[_Rt_].reg);
                        InvalidateCPURegs();
                        CALLFunc((u32)psxRcntRmode);

                        SetDstCPUReg(3);
                        PutHWReg32(_Rt_);
						return;

					case 0x1f801108: case 0x1f801118: case 0x1f801128:
						if (!_Rt_) return;

                        ReserveArgs(1);
                        LIW(PutHWRegSpecial(ARG1), (addr >> 4) & 0x3);
                        DisposeHWReg(iRegs[_Rt_].reg);
                        InvalidateCPURegs();
                        CALLFunc((u32)psxRcntRtarget);

                        SetDstCPUReg(3);
                        PutHWReg32(_Rt_);
						return;
					}
		}
	//	SysPrintf("unhandled r16u %x\n", addr);
	}

	preMemRead();
	if (wos_read_to(2, 0)) return;
	WOS_MEM_READ(2, psxMemRead16);
	if (_Rt_) {
		SetDstCPUReg(3);
		PutHWReg32(_Rt_);
	}
}

//REC_FUNC(LW);
void psxLW();
static void recLW() {
// Rt = mem[Rs + Im] (unsigned)

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (Config.pR3000Fix == 2)
    {
        iFlushRegs(0);
        LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
        STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
        LIW(PutHWRegSpecial(PSXPC), (u32)pc);
        FlushAllHWReg();
        CALLFunc((u32)psxLW);
        return;
    }

	if (IsConst(_Rs_)) {
		u32 addr = iRegs[_Rs_].k + _Imm_;
		int t = addr >> 16;

		if ((t & 0xfff0) == 0xbfc0) {
			if (!_Rt_) return;
			// since bios is readonly it won't change
			MapConst(_Rt_, psxRu32(addr));
			return;
		}
		if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
			if (!_Rt_) return;

			LIW(PutHWReg32(_Rt_), (u32)&psxM[addr & 0x1fffff]);
			LWBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
			return;
		}
		if (t == 0x1f80 && addr < 0x1f801000) {
			if (!_Rt_) return;

			LIW(PutHWReg32(_Rt_), (u32)&psxH[addr & 0xfff]);
			LWBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
			return;
		}
		if (t == 0x1f80) {
			switch (addr) {
				case 0x1f801080: case 0x1f801084: case 0x1f801088:
				case 0x1f801090: case 0x1f801094: case 0x1f801098:
				case 0x1f8010a0: case 0x1f8010a4: case 0x1f8010a8:
				case 0x1f8010b0: case 0x1f8010b4: case 0x1f8010b8:
				case 0x1f8010c0: case 0x1f8010c4: case 0x1f8010c8:
				case 0x1f8010d0: case 0x1f8010d4: case 0x1f8010d8:
				case 0x1f8010e0: case 0x1f8010e4: case 0x1f8010e8:
				case 0x1f801070: case 0x1f801074:
				case 0x1f8010f0: case 0x1f8010f4:
					if (!_Rt_) return;

					LIW(PutHWReg32(_Rt_), (u32)&psxH[addr & 0xffff]);
					LWBRX(PutHWReg32(_Rt_), 0, GetHWReg32(_Rt_));
					return;

				case 0x1f801810:
					if (!_Rt_) return;

					DisposeHWReg(iRegs[_Rt_].reg);
					InvalidateCPURegs();
					CALLFunc((u32)wos_gpu_read_data);

					SetDstCPUReg(3);
					PutHWReg32(_Rt_);
					return;

				case 0x1f801814:
					if (!_Rt_) return;

					DisposeHWReg(iRegs[_Rt_].reg);
					InvalidateCPURegs();
					CALLFunc((u32)wos_gpu_read_status);

					SetDstCPUReg(3);
					PutHWReg32(_Rt_);
					return;
			}
		}
//		SysPrintf("unhandled r32 %x\n", addr);
	}

	preMemRead();
	if (wos_read_to(4, 0)) return;
	WOS_MEM_READ(4, psxMemRead32);
	if (_Rt_) {
		SetDstCPUReg(3);
		PutHWReg32(_Rt_);
	}
}

REC_FUNC(LWL);
REC_FUNC(LWR);
REC_FUNC(SWL);
REC_FUNC(SWR);

//REC_FUNC(SB);
static void recSB() {
// mem[Rs + Im] = Rt

	/*if (IsConst(_Rs_)) {
		u32 addr = iRegs[_Rs_].k + _Imm_;
		int t = addr >> 16;

		if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
			if (IsConst(_Rt_)) {
				MOV8ItoM((u32)&psxM[addr & 0x1fffff], (u8)iRegs[_Rt_].k);
			} else {
				MOV8MtoR(EAX, (u32)&psxRegs.GPR.r[_Rt_]);
				MOV8RtoM((u32)&psxM[addr & 0x1fffff], EAX);
			}
			return;
		}
		if (t == 0x1f80 && addr < 0x1f801000) {
			if (IsConst(_Rt_)) {
				MOV8ItoM((u32)&psxH[addr & 0xfff], (u8)iRegs[_Rt_].k);
			} else {
				MOV8MtoR(EAX, (u32)&psxRegs.GPR.r[_Rt_]);
				MOV8RtoM((u32)&psxH[addr & 0xfff], EAX);
			}
			return;
		}
//		SysPrintf("unhandled w8 %x\n", addr);
	}*/

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	preMemWrite(1);
	WOS_MEM_WRITE(1, psxMemWrite8);
}

//REC_FUNC(SH);
static void recSH() {
// mem[Rs + Im] = Rt

	/*if (IsConst(_Rs_)) {
		u32 addr = iRegs[_Rs_].k + _Imm_;
		int t = addr >> 16;

		if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
			if (IsConst(_Rt_)) {
				MOV16ItoM((u32)&psxM[addr & 0x1fffff], (u16)iRegs[_Rt_].k);
			} else {
				MOV16MtoR(EAX, (u32)&psxRegs.GPR.r[_Rt_]);
				MOV16RtoM((u32)&psxM[addr & 0x1fffff], EAX);
			}
			return;
		}
		if (t == 0x1f80 && addr < 0x1f801000) {
			if (IsConst(_Rt_)) {
				MOV16ItoM((u32)&psxH[addr & 0xfff], (u16)iRegs[_Rt_].k);
			} else {
				MOV16MtoR(EAX, (u32)&psxRegs.GPR.r[_Rt_]);
				MOV16RtoM((u32)&psxH[addr & 0xfff], EAX);
			}
			return;
		}
		if (t == 0x1f80) {
			if (addr >= 0x1f801c00 && addr < 0x1f801e00) {
				if (IsConst(_Rt_)) {
					PUSH32I(iRegs[_Rt_].k);
				} else {
					PUSH32M((u32)&psxRegs.GPR.r[_Rt_]);
				}
				PUSH32I  (addr);
				CALL32M  ((u32)&SPU_writeRegister);
#ifndef __WIN32__
				resp+= 8;
#endif
				return;
			}
		}
//		SysPrintf("unhandled w16 %x\n", addr);
	}*/

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	preMemWrite(2);
	WOS_MEM_WRITE(2, psxMemWrite16);
}

//REC_FUNC(SW);
static void recSW() {
// mem[Rs + Im] = Rt
	//u32 *b1, *b2;
#if 0
	if (IsConst(_Rs_)) {
		u32 addr = iRegs[_Rs_].k + _Imm_;
		int t = addr >> 16;

		if ((t & 0x1fe0) == 0 && (t & 0x1fff) != 0) {
			LIW(0, addr & 0x1fffff);
			STWBRX(GetHWReg32(_Rt_), GetHWRegSpecial(PSXMEM), 0);
			return;
		}
		if (t == 0x1f80 && addr < 0x1f801000) {
			LIW(0, (u32)&psxH[addr & 0xfff]);
			STWBRX(GetHWReg32(_Rt_), 0, 0);
			return;
		}
		if (t == 0x1f80) {
			switch (addr) {
				case 0x1f801080: case 0x1f801084:
				case 0x1f801090: case 0x1f801094:
				case 0x1f8010a0: case 0x1f8010a4:
				case 0x1f8010b0: case 0x1f8010b4:
				case 0x1f8010c0: case 0x1f8010c4:
				case 0x1f8010d0: case 0x1f8010d4:
				case 0x1f8010e0: case 0x1f8010e4:
				case 0x1f801074:
				case 0x1f8010f0:
					LIW(0, (u32)&psxH[addr & 0xffff]);
					STWBRX(GetHWReg32(_Rt_), 0, 0);
					return;

/*				case 0x1f801810:
					if (IsConst(_Rt_)) {
						PUSH32I(iRegs[_Rt_].k);
					} else {
						PUSH32M((u32)&psxRegs.GPR.r[_Rt_]);
					}
					CALL32M((u32)&GPU_writeData);
#ifndef __WIN32__
					resp+= 4;
#endif
					return;

				case 0x1f801814:
					if (IsConst(_Rt_)) {
						PUSH32I(iRegs[_Rt_].k);
					} else {
						PUSH32M((u32)&psxRegs.GPR.r[_Rt_]);
					}
					CALL32M((u32)&GPU_writeStatus);
#ifndef __WIN32__
					resp+= 4;
#endif*/
			}
		}
//		SysPrintf("unhandled w32 %x\n", addr);
	}

/*	LIS(0, 0x0079 + ((_Imm_ <= 0) ? 1 : 0));
	CMPLW(GetHWReg32(_Rs_), 0);
	BGE_L(b1);

	//SaveContext();
	ADDI(0, GetHWReg32(_Rs_), _Imm_);
	RLWINM(0, GetHWReg32(_Rs_), 0, 11, 31);
	STWBRX(GetHWReg32(_Rt_), GetHWRegSpecial(PSXMEM), 0);
	B_L(b2);

	B_DST(b1);*/
#endif
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	preMemWrite(4);
	WOS_MEM_WRITE(4, psxMemWrite32);

	//B_DST(b2);
}

//REC_FUNC(SLL);
void psxSLL();
static void recSLL() {
// Rd = Rt << Sa
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (Config.pR3000Fix == 4)
    {
        iFlushRegs(0);
        LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
        STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
        LIW(PutHWRegSpecial(PSXPC), (u32)pc);
        FlushAllHWReg();
        CALLFunc((u32)psxSLL);
        return;
    }

    if (IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rt_].k << _Sa_);
    } else
    {
        //SLWI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), _Sa_);
        int rtIdx = GetHWReg32(_Rt_);
        int rdIdx = PutHWReg32(_Rd_);
        SLWI(rdIdx, rtIdx, _Sa_);
        STW(rdIdx, OFFSET(&psxRegs, &psxRegs.GPR.r[_Rd_]), GetHWRegSpecial(PSXREGS));
    }
}

//REC_FUNC(SRL);
static void recSRL() {
// Rd = Rt >> Sa
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (!_Rd_) return;

    if (IsConst(_Rt_)) {
        MapConst(_Rd_, iRegs[_Rt_].k >> _Sa_);
    } else {
        SRWI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), _Sa_);
    }
}

//REC_FUNC(SRA);
void psxSRA();
static void recSRA() {
// Rd = Rt >> Sa
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    if (Config.pR3000Fix == 3)
    {
        iFlushRegs(0);
        LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
        STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
        LIW(PutHWRegSpecial(PSXPC), (u32)pc);
        FlushAllHWReg();
        CALLFunc((u32)psxSRA);
        return;
    }

    if (!_Rd_) return;

    if (IsConst(_Rt_)) {
        MapConst(_Rd_, (s32)iRegs[_Rt_].k >> _Sa_);
    } else {
        SRAWI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), _Sa_);
    }
}


/* - shift ops - */
//REC_FUNC(SLLV);
static void recSLLV() {
// Rd = Rt << Rs
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rd_) return;

	if (IsConst(_Rt_) && IsConst(_Rs_)) {
		MapConst(_Rd_, iRegs[_Rt_].k << (iRegs[_Rs_].k & 0x1F));
	} else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
		SLWI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), (iRegs[_Rs_].k & 0x1F));
	} else {
	    //SLW(PutHWReg32(_Rd_), GetHWReg32(_Rt_), GetHWReg32(_Rs_));
	    iFlushRegs(0);
	    ANDI_(0, GetHWReg32(_Rs_), 0x1F);
		SLW(PutHWReg32(_Rd_), GetHWReg32(_Rt_), 0);
	}
}

//REC_FUNC(SRLV);
static void recSRLV() {
// Rd = Rt >> Rs
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rd_) return;

	if (IsConst(_Rt_) && IsConst(_Rs_)) {
		MapConst(_Rd_, iRegs[_Rt_].k >> (iRegs[_Rs_].k & 0x1F));
	} else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
		SRWI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), (iRegs[_Rs_].k & 0x1F));
	} else {
	    //SRW(PutHWReg32(_Rd_), GetHWReg32(_Rt_), GetHWReg32(_Rs_));
	    iFlushRegs(0);
	    ANDI_(0, GetHWReg32(_Rs_), 0x1F);
		SRW(PutHWReg32(_Rd_), GetHWReg32(_Rt_), 0);
	}
}

//REC_FUNC(SRAV);
static void recSRAV() {
// Rd = Rt >> Rs
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rd_) return;

	if (IsConst(_Rt_) && IsConst(_Rs_)) {
		MapConst(_Rd_, (s32)iRegs[_Rt_].k >> (iRegs[_Rs_].k & 0x1F));
	} else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
		SRAWI(PutHWReg32(_Rd_), GetHWReg32(_Rt_), (iRegs[_Rs_].k & 0x1F));
	} else {
	    //SRAW(PutHWReg32(_Rd_), GetHWReg32(_Rt_), GetHWReg32(_Rs_));
        iFlushRegs(0);
	    ANDI_(0, GetHWReg32(_Rs_), 0x1F);
		SRAW(PutHWReg32(_Rd_), GetHWReg32(_Rt_), 0);
	}
}

//REC_SYS(SYSCALL);
void psxSYSCALL();
static void recSYSCALL() {
//	dump=1;
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	iFlushRegs(0);

	ReserveArgs(3);
	LIW(PutHWRegSpecial(PSXPC), pc - 4);
	LIW(PutHWRegSpecial(ARG1), 0x20);
	LIW(PutHWRegSpecial(ARG2), (branch == 1 ? 1 : 0));
	LIW(PutHWRegSpecial(ARG3), (&psxRegs.CP0));
	FlushAllHWReg();
	CALLFunc ((u32)psxException);

	branch = 2;
	iRet();
}

//REC_SYS(BREAK);
void psxBREAK();
static void recBREAK() {
//	dump=1;
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	iFlushRegs(0);

	ReserveArgs(3);
	LIW(PutHWRegSpecial(PSXPC), pc - 4);
	LIW(PutHWRegSpecial(ARG1), 0x24);
	LIW(PutHWRegSpecial(ARG2), (branch == 1 ? 1 : 0));
	LIW(PutHWRegSpecial(ARG3), (&psxRegs.CP0));
	FlushAllHWReg();
	CALLFunc ((u32)psxException);

	branch = 2;
	iRet();
}

//REC_FUNC(MFHI);
static void recMFHI() {
// Rd = Hi
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rd_) return;

	if (IsConst(REG_HI)) {
		MapConst(_Rd_, iRegs[REG_HI].k);
	} else {
		MapCopy(_Rd_, REG_HI);
	}
}

//REC_FUNC(MTHI);
static void recMTHI() {
// Hi = Rs

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (IsConst(_Rs_)) {
		MapConst(REG_HI, iRegs[_Rs_].k);
	} else {
		MapCopy(REG_HI, _Rs_);
	}
}

//REC_FUNC(MFLO);
static void recMFLO() {
// Rd = Lo
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rd_) return;

	if (IsConst(REG_LO)) {
		MapConst(_Rd_, iRegs[REG_LO].k);
	} else {
		MapCopy(_Rd_, REG_LO);
	}
}

//REC_FUNC(MTLO);
static void recMTLO() {
// Lo = Rs

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (IsConst(_Rs_)) {
		MapConst(REG_LO, iRegs[_Rs_].k);
	} else {
		MapCopy(REG_LO, _Rs_);
	}
}

/* - branch ops - */

//REC_BRANCH(BLTZ);
static void recBLTZ() {
// Branch if Rs < 0
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	u32 bpc = _Imm_ * 4 + pc;
	u32 *b;

	if (IsConst(_Rs_)) {
		if ((s32)iRegs[_Rs_].k < 0) {
			iJump(bpc); return;
		} else {
			iJump(pc+4); return;
		}
	}

	CMPWI(GetHWReg32(_Rs_), 0);
	BLT_L(b);

	iBranch(pc+4, 1);

	B_DST(b);

	iBranch(bpc, 0);
	pc+=4;
}

//REC_BRANCH(BGTZ);
static void recBGTZ() {
// Branch if Rs > 0
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    u32 bpc = _Imm_ * 4 + pc;
    u32 *b;

    if (IsConst(_Rs_)) {
        if ((s32)iRegs[_Rs_].k > 0) {
            iJump(bpc); return;
        } else {
            iJump(pc+4); return;
        }
    }

    CMPWI(GetHWReg32(_Rs_), 0);
    BGT_L(b);

    iBranch(pc+4, 1);

    B_DST(b);

    iBranch(bpc, 0);
    pc+=4;
}

//REC_BRANCH(BLTZAL);
static void recBLTZAL() {
// Branch if Rs < 0
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    u32 bpc = _Imm_ * 4 + pc;
    u32 *b;

    if (IsConst(_Rs_)) {
        if ((s32)iRegs[_Rs_].k < 0) {
            MapConst(31, pc + 4);

            iJump(bpc); return;
        } else {
            iJump(pc+4); return;
        }
    }

    CMPWI(GetHWReg32(_Rs_), 0);
    BLT_L(b);

    iBranch(pc+4, 1);

    B_DST(b);

    MapConst(31, pc + 4);

    iBranch(bpc, 0);
    pc+=4;
}

//REC_BRANCH(BGEZAL);
static void recBGEZAL() {
// Branch if Rs >= 0
    #ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
    u32 bpc = _Imm_ * 4 + pc;
    u32 *b;

    if (IsConst(_Rs_)) {
        if ((s32)iRegs[_Rs_].k >= 0) {
            MapConst(31, pc + 4);

            iJump(bpc); return;
        } else {
            iJump(pc+4); return;
        }
    }

    CMPWI(GetHWReg32(_Rs_), 0);
    BGE_L(b);

    iBranch(pc+4, 1);

    B_DST(b);

    MapConst(31, pc + 4);

    iBranch(bpc, 0);
    pc+=4;
}

//REC_BRANCH(J);
static void recJ() {
// j target

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	iJump(_Target_ * 4 + (pc & 0xf0000000));
}

//REC_BRANCH(JAL);
static void recJAL() {
// jal target
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	MapConst(31, pc + 4);

	iJump(_Target_ * 4 + (pc & 0xf0000000));
}

//REC_BRANCH(JR);
void psxJR();
static void recJR() {
// jr Rs

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (IsConst(_Rs_)) {
		iJump(iRegs[_Rs_].k);
		//LIW(PutHWRegSpecial(TARGET), iRegs[_Rs_].k);
	} else {
	    if (Config.pR3000Fix == 1)
        {
            iFlushRegs(0);
            LIW(PutHWRegSpecial(ARG1), (u32)psxRegs.code);
            STW(GetHWRegSpecial(ARG1), OFFSET(&psxRegs, &psxRegs.code), GetHWRegSpecial(PSXREGS));
            LIW(PutHWRegSpecial(PSXPC), (u32)pc);
            FlushAllHWReg();
            CALLFunc((u32)psxJR);
            branch = 2;
            iRet();
        }
        else
        {
            MR(PutHWRegSpecial(TARGET), GetHWReg32(_Rs_));
		    SetBranch();
        }
	}
}

//REC_BRANCH(JALR);
static void recJALR() {
// jalr Rs

	if (_Rd_) {
		MapConst(_Rd_, pc + 4);
	}

	if (IsConst(_Rs_)) {
		iJump(iRegs[_Rs_].k);
		//LIW(PutHWRegSpecial(TARGET), iRegs[_Rs_].k);
	} else {
		MR(PutHWRegSpecial(TARGET), GetHWReg32(_Rs_));
		SetBranch();
	}
}

//REC_BRANCH(BEQ);
static void recBEQ() {
// Branch if Rs == Rt
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	u32 bpc = _Imm_ * 4 + pc;

	if (_Rs_ == _Rt_) {
		iJump(bpc);
	}
	else {
		if (IsConst(_Rs_) && IsConst(_Rt_)) {
			if (iRegs[_Rs_].k == iRegs[_Rt_].k) {
				iJump(bpc); return;
			} else {
				iJump(pc+4); return;
			}
		}
		else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
			if ((iRegs[_Rs_].k & 0xffff) == iRegs[_Rs_].k) {
				CMPLWI(GetHWReg32(_Rt_), iRegs[_Rs_].k);
			}
			else if ((s32)(s16)iRegs[_Rs_].k == (s32)iRegs[_Rs_].k) {
				CMPWI(GetHWReg32(_Rt_), iRegs[_Rs_].k);
			}
			else {
				CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
			}
		}
		else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
			if ((iRegs[_Rt_].k & 0xffff) == iRegs[_Rt_].k) {
				CMPLWI(GetHWReg32(_Rs_), iRegs[_Rt_].k);
			}
			else if ((s32)(s16)iRegs[_Rt_].k == (s32)iRegs[_Rt_].k) {
				CMPWI(GetHWReg32(_Rs_), iRegs[_Rt_].k);
			}
			else {
				CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
			}
		}
		else {
			CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}
		u32 *b;

		BEQ_L(b);

		iBranch(pc+4, 1);

		B_DST(b);

		iBranch(bpc, 0);
		pc+=4;
	}
}

//REC_BRANCH(BNE);
static void recBNE() {
// Branch if Rs != Rt
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	u32 bpc = _Imm_ * 4 + pc;

	if (_Rs_ == _Rt_) {
		iJump(pc+4);
	}
	else {
		if (IsConst(_Rs_) && IsConst(_Rt_)) {
			if (iRegs[_Rs_].k != iRegs[_Rt_].k) {
				iJump(bpc); return;
			} else {
				iJump(pc+4); return;
			}
		}
		else if (IsConst(_Rs_) && !IsMapped(_Rs_)) {
			if ((iRegs[_Rs_].k & 0xffff) == iRegs[_Rs_].k) {
				CMPLWI(GetHWReg32(_Rt_), iRegs[_Rs_].k);
			}
			else if ((s32)(s16)iRegs[_Rs_].k == (s32)iRegs[_Rs_].k) {
				CMPWI(GetHWReg32(_Rt_), iRegs[_Rs_].k);
			}
			else {
				CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
			}
		}
		else if (IsConst(_Rt_) && !IsMapped(_Rt_)) {
			if ((iRegs[_Rt_].k & 0xffff) == iRegs[_Rt_].k) {
				CMPLWI(GetHWReg32(_Rs_), iRegs[_Rt_].k);
			}
			else if ((s32)(s16)iRegs[_Rt_].k == (s32)iRegs[_Rt_].k) {
				CMPWI(GetHWReg32(_Rs_), iRegs[_Rt_].k);
			}
			else {
				CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
			}
		}
		else {
			CMPLW(GetHWReg32(_Rs_), GetHWReg32(_Rt_));
		}

		u32 *b;
		BNE_L(b);

		iBranch(pc+4, 1);

		B_DST(b);

		iBranch(bpc, 0);
		pc+=4;
	}
}

//REC_BRANCH(BLEZ);
static void recBLEZ() {
// Branch if Rs <= 0
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	u32 bpc = _Imm_ * 4 + pc;
	u32 *b;

	if (IsConst(_Rs_)) {
		if ((s32)iRegs[_Rs_].k <= 0) {
			iJump(bpc); return;
		} else {
			iJump(pc+4); return;
		}
	}

	CMPWI(GetHWReg32(_Rs_), 0);
	BLE_L(b);

	iBranch(pc+4, 1);

	B_DST(b);

	iBranch(bpc, 0);
	pc+=4;
}

//REC_BRANCH(BGEZ);
static void recBGEZ() {
// Branch if Rs >= 0
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	u32 bpc = _Imm_ * 4 + pc;
	u32 *b;

	if (IsConst(_Rs_)) {
		if ((s32)iRegs[_Rs_].k >= 0) {
			iJump(bpc); return;
		} else {
			iJump(pc+4); return;
		}
	}

	CMPWI(GetHWReg32(_Rs_), 0);
	BGE_L(b);

	iBranch(pc+4, 1);

	B_DST(b);

	iBranch(bpc, 0);
	pc+=4;
}


REC_FUNC(RFE);

//REC_FUNC(MFC0);
static void recMFC0() {
// Rt = Cop0->Rd
	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	if (!_Rt_) return;

	LWZ(PutHWReg32(_Rt_), OFFSET(&psxRegs, &psxRegs.CP0.r[_Rd_]), GetHWRegSpecial(PSXREGS));
}

//REC_FUNC(CFC0);
static void recCFC0() {
// Rt = Cop0->Rd

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	recMFC0();
}

//REC_FUNC(MTC0);
void MTC0(int reg, u32 val);
static void recMTC0() {
// Cop0->Rd = Rt

	#ifdef SHOW_DEBUG
    printFunctionLog();
    #endif // SHOW_DEBUG
	/*if (IsConst(_Rt_)) {
		switch (_Rd_) {
			case 12:
				MOV32ItoM((u32)&psxRegs.CP0.r[_Rd_], iRegs[_Rt_].k);
				break;
			case 13:
				MOV32ItoM((u32)&psxRegs.CP0.r[_Rd_], iRegs[_Rt_].k & ~(0xfc00));
				break;
			default:
				MOV32ItoM((u32)&psxRegs.CP0.r[_Rd_], iRegs[_Rt_].k);
				break;
		}
	} else*/ {
		switch (_Rd_) {
			case 12:
			case 13:
				//RLWINM(0,GetHWReg32(_Rt_),0,22,15); // & ~(0xfc00)
				//STW(0, OFFSET(&psxRegs, &psxRegs.CP0.r[_Rd_]), GetHWRegSpecial(PSXREGS));
				break;
			default:
				STW(GetHWReg32(_Rt_), OFFSET(&psxRegs, &psxRegs.CP0.r[_Rd_]), GetHWRegSpecial(PSXREGS));
				break;
		}
	}

	if (_Rd_ == 12 || _Rd_ == 13) {
		iFlushRegs(0);
		LIW(PutHWRegSpecial(PSXPC), (u32)pc);
		LIW(PutHWRegSpecial(ARG1), _Rd_);
		MR(PutHWRegSpecial(ARG2), GetHWReg32(_Rt_));
		FlushAllHWReg();
		CALLFunc((u32)MTC0);
//		if(_Rd_ == 12) {
//		  LWZ(0, OFFSET(&psxRegs, &psxRegs.interrupt), GetHWRegSpecial(PSXREGS));
//		  ORIS(0, 0, 0x8000);
//		  STW(0, OFFSET(&psxRegs, &psxRegs.interrupt), GetHWRegSpecial(PSXREGS));
//		}
		branch = 2;
		iRet();
	}
}

//REC_FUNC(CTC0);
static void recCTC0() {
// Cop0->Rd = Rt

	recMTC0();
}

// GTE function callers
CP2_FUNC(MFC2);
CP2_FUNC(MTC2);
CP2_FUNC(CFC2);
CP2_FUNC(CTC2);
CP2_FUNC(LWC2);
CP2_FUNC(SWC2);

CP2_FUNCNC_OP(RTPS);
CP2_FUNCX(OP);
CP2_FUNCNC(NCLIP);
CP2_FUNCX(DPCS);
CP2_FUNCX(INTPL);
CP2_FUNCX(MVMVA);
CP2_FUNCNC_OP(NCDS);
CP2_FUNCNC_OP(NCDT);
CP2_FUNCNC_OP(CDP);
CP2_FUNCNC_OP(NCCS);
CP2_FUNCNC_OP(CC);
CP2_FUNCNC_OP(NCS);
CP2_FUNCNC_OP(NCT);
CP2_FUNCX(SQR);
CP2_FUNCX(DCPL);
CP2_FUNCNC_OP(DPCT);
CP2_FUNCNC(AVSZ3);
CP2_FUNCNC(AVSZ4);
CP2_FUNCX(RTPT);
CP2_FUNCX(GPF);
CP2_FUNCX(GPL);
CP2_FUNCNC_OP(NCCT);

#if defined(__WARPOS__) && defined(WOS_PROFCPU)
/* [prof] gte ops: each operation's share of the GTE time and its count. */
#define WOS_GTE_ROW(f) { #f, wos_gtec_##f },
void wos_gte_report(char *line, int size, unsigned frames)
{
	static const struct { const char *name; u32 *c; } t[] = {
		WOS_GTE_ROW(RTPS) WOS_GTE_ROW(RTPT) WOS_GTE_ROW(NCLIP) WOS_GTE_ROW(AVSZ3)
		WOS_GTE_ROW(AVSZ4) WOS_GTE_ROW(MVMVA) WOS_GTE_ROW(OP) WOS_GTE_ROW(DPCS)
		WOS_GTE_ROW(INTPL) WOS_GTE_ROW(NCDS) WOS_GTE_ROW(NCDT) WOS_GTE_ROW(CDP)
		WOS_GTE_ROW(NCCS) WOS_GTE_ROW(CC) WOS_GTE_ROW(NCS) WOS_GTE_ROW(NCT)
		WOS_GTE_ROW(SQR) WOS_GTE_ROW(DCPL) WOS_GTE_ROW(DPCT) WOS_GTE_ROW(GPF)
		WOS_GTE_ROW(GPL) WOS_GTE_ROW(NCCT) WOS_GTE_ROW(MFC2) WOS_GTE_ROW(MTC2)
		WOS_GTE_ROW(CFC2) WOS_GTE_ROW(CTC2) WOS_GTE_ROW(LWC2) WOS_GTE_ROW(SWC2)
	};
	u32 total = 0;
	int i, len = 0;
	for (i = 0; i < (int)(sizeof t / sizeof t[0]); i++)
		total += t[i].c[0];
	for (i = 0; i < (int)(sizeof t / sizeof t[0]) && len < size - 40; i++) {
		if (t[i].c[1] && total)
			len += snprintf(line + len, size - len, " %s %lu%% x%lu", t[i].name,
			                (unsigned long)((u64)t[i].c[0] * 100 / total),
			                (unsigned long)(t[i].c[1] / (frames ? frames : 1)));
		t[i].c[0] = t[i].c[1] = 0;
	}
	line[len] = 0;
}
#endif

#ifdef __WARPOS__
/* The GTE data moves in the translated code (Tekken 3: ~25000 GTE
 * operations a frame, most of them moves, each a call with every register
 * flushed around it). Registers with side effects keep the call. */
static void wos_cop2_idle(void)
{
	if (pc < cop2readypc) idlecyclecount += ((cop2readypc - pc)>>2);
}

#define CP2D_OFF(n) OFFSET(&psxRegs, &psxRegs.CP2D.r[n])

static void recMTC2w() {
	int rd = _Rd_;
	if (rd == 15 || rd == 28 || rd == 30 || rd == 31) {
		recMTC2();
		return;
	}
	wos_cop2_idle();
	STW(GetHWReg32(_Rt_), CP2D_OFF(rd), GetHWRegSpecial(PSXREGS));
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}

static void recMFC2w() {
	int rd = _Rd_, t;
	if (rd == 15 || rd == 28 || rd == 29) {
		recMFC2();
		return;
	}
	if (!_Rt_)
		return;
	wos_cop2_idle();
	t = PutHWReg32(_Rt_);
	switch (rd) {
	case 1: case 3: case 5: case 8: case 9: case 10: case 11:
		/* the low half, sign-extended, also written back (as MFC2 does) */
		LHA(t, CP2D_OFF(rd) + 2, GetHWRegSpecial(PSXREGS));
		STW(t, CP2D_OFF(rd), GetHWRegSpecial(PSXREGS));
		break;
	case 7: case 16: case 17: case 18: case 19:
		LHZ(t, CP2D_OFF(rd) + 2, GetHWRegSpecial(PSXREGS));
		STW(t, CP2D_OFF(rd), GetHWRegSpecial(PSXREGS));
		break;
	default:
		LWZ(t, CP2D_OFF(rd), GetHWRegSpecial(PSXREGS));
		break;
	}
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}

static void recLWC2w() {
	int rt = _Rt_, rs;
	if (rt == 15 || rt == 28 || rt == 30 || rt == 31 || !wos_fast_on()) {
		recLWC2();
		return;
	}
	wos_cop2_idle();
	ReserveArgs(1);
	rs = GetHWReg32(_Rs_);
	ADDI(PutHWRegSpecial(ARG1), rs, _Imm_);
	wos_mem_prepare();
	wos_fast_read(4, (u32)psxMemRead32);
	STW(3, CP2D_OFF(rt), GetHWRegSpecial(PSXREGS));
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}

static void recSWC2w() {
	int rt = _Rt_, rs;
	switch (rt) {
	case 1: case 3: case 5: case 7: case 8: case 9: case 10: case 11:
	case 15: case 16: case 17: case 18: case 19: case 28: case 29:
		recSWC2();
		return;
	}
	if (!wos_fast_on()) {
		recSWC2();
		return;
	}
	wos_cop2_idle();
	ReserveArgs(2);
	rs = GetHWReg32(_Rs_);
	ADDI(PutHWRegSpecial(ARG1), rs, _Imm_);
	LWZ(PutHWRegSpecial(ARG2), CP2D_OFF(rt), GetHWRegSpecial(PSXREGS));
	wos_mem_prepare();
	wos_fast_write(4, (u32)psxMemWrite32);
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}
/* The control register moves in the translated code too (Tekken 3: ~1850
 * CTC2 a frame, each a call with every register -- and the pinned ones --
 * flushed and loaded again). FLAG (31) keeps the call. SetEnv WSX_CTC2 0:
 * all of them through C, as before. */
static int wos_ctc2 = -1;
#define CP2C_OFF(n) OFFSET(&psxRegs, &psxRegs.CP2C.r[n])
static void recCTC2w() {
	int rd = _Rd_, t;
	if (wos_ctc2 < 0)
		wos_ctc2 = wos_env_int("WSX_CTC2", 1);
	if (rd == 31 || !wos_ctc2) {
		recCTC2();
		return;
	}
	wos_cop2_idle();
	t = GetHWReg32(_Rt_);
	switch (rd) {
	case 4: case 12: case 20: case 26: case 27: case 29: case 30:
		EXTSH(0, t);
		STW(0, CP2C_OFF(rd), GetHWRegSpecial(PSXREGS));
		break;
	default:
		STW(t, CP2C_OFF(rd), GetHWRegSpecial(PSXREGS));
		break;
	}
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}

static void recCFC2w() {
	if (wos_ctc2 < 0)
		wos_ctc2 = wos_env_int("WSX_CTC2", 1);
	if (!wos_ctc2) {
		recCFC2();
		return;
	}
	if (!_Rt_)
		return;
	wos_cop2_idle();
	LWZ(PutHWReg32(_Rt_), CP2C_OFF(_Rd_), GetHWRegSpecial(PSXREGS));
	cop2readypc = pc + (psxCP2time[_fFunct_(psxRegs.code)]<<2);
}
#define recCTC2_T recCTC2w
#define recCFC2_T recCFC2w
#define recMTC2_T recMTC2w
#define recMFC2_T recMFC2w
#define recLWC2_T recLWC2w
#define recSWC2_T recSWC2w
#else
#define recCTC2_T recCTC2
#define recCFC2_T recCFC2
#define recMTC2_T recMTC2
#define recMFC2_T recMFC2
#define recLWC2_T recLWC2
#define recSWC2_T recSWC2
#endif

//REC_FUNC(HLE);
static void recHLE() {
	iFlushRegs(0);
	FlushAllHWReg();
	#ifdef DISP_DEBUG
	sprintf(txtbuffer, "recHLE ");
	DEBUG_print(txtbuffer, DBG_SPU3);
	#endif // DISP_DEBUG

    uint32_t hleCode = psxRegs.code & 0x03ffffff;
    if (hleCode >= (sizeof(psxHLEt) / sizeof(psxHLEt[0]))) {
        CALLFunc((u32)psxHLEt[0]); // call dummy function
    } else {
        CALLFunc((u32)psxHLEt[hleCode]);
    }
//	if ((psxRegs.code & 0x3ffffff) == (psxRegs.code & 0x7)) {
//		CALLFunc((u32)psxHLEt[psxRegs.code & 0x7]);
//	} else {
//		// somebody else must have written to current opcode for this to happen!!!!
//		CALLFunc((u32)psxHLEt[0]); // call dummy function
//	}

    // upd xjsxjs197 start
	//count = idlecyclecount + (pc - pcold)/4 + 20;
	count = (idlecyclecount + (pc - pcold) / 4 + 20) * cycleMult / 100;
	// upd xjsxjs197 end

	ADDI(PutHWRegSpecial(CYCLECOUNT), GetHWRegSpecial(CYCLECOUNT), count);
	FlushAllHWReg();
	CALLFunc((u32)psxBranchTest);
	Return();

	branch = 2;
}

static void (*recBSC[64])() = {
	recSPECIAL, recREGIMM, recJ   , recJAL  , recBEQ , recBNE , recBLEZ, recBGTZ,
	recADDI   , recADDIU , recSLTI, recSLTIU, recANDI, recORI , recXORI, recLUI ,
	recCOP0   , recNULL  , recCOP2, recNULL , recNULL, recNULL, recNULL, recNULL,
	recNULL   , recNULL  , recNULL, recNULL , recNULL, recNULL, recNULL, recNULL,
	recLB     , recLH    , recLWL , recLW   , recLBU , recLHU , recLWR , recNULL,
	recSB     , recSH    , recSWL , recSW   , recNULL, recNULL, recSWR , recNULL,
	recNULL   , recNULL  , recLWC2_T, recNULL , recNULL, recNULL, recNULL, recNULL,
	recNULL   , recNULL  , recSWC2_T, recHLE  , recNULL, recNULL, recNULL, recNULL
};

static void (*recSPC[64])() = {
	recSLL , recNULL, recSRL , recSRA , recSLLV   , recNULL , recSRLV, recSRAV,
	recJR  , recJALR, recNULL, recNULL, recSYSCALL, recBREAK, recNULL, recNULL,
	recMFHI, recMTHI, recMFLO, recMTLO, recNULL   , recNULL , recNULL, recNULL,
	recMULT, recMULTU, recDIV, recDIVU, recNULL   , recNULL , recNULL, recNULL,
	recADD , recADDU, recSUB , recSUBU, recAND    , recOR   , recXOR , recNOR ,
	recNULL, recNULL, recSLT , recSLTU, recNULL   , recNULL , recNULL, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL   , recNULL , recNULL, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL   , recNULL , recNULL, recNULL
};

static void (*recREG[32])() = {
	recBLTZ  , recBGEZ  , recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recNULL  , recNULL  , recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recBLTZAL, recBGEZAL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recNULL  , recNULL  , recNULL, recNULL, recNULL, recNULL, recNULL, recNULL
};

static void (*recCP0[32])() = {
	recMFC0, recNULL, recCFC0, recNULL, recMTC0, recNULL, recCTC0, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recRFE , recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL
};

static void (*recCP2[64])(struct psxCP2Regs *regs) = {
	recBASIC, recRTPS , recNULL , recNULL, recNULL, recNULL , recNCLIP, recNULL, // 00
	recNULL , recNULL , recNULL , recNULL, recOP  , recNULL , recNULL , recNULL, // 08
	recDPCS , recINTPL, recMVMVA, recNCDS, recCDP , recNULL , recNCDT , recNULL, // 10
	recNULL , recNULL , recNULL , recNCCS, recCC  , recNULL , recNCS  , recNULL, // 18
	recNCT  , recNULL , recNULL , recNULL, recNULL, recNULL , recNULL , recNULL, // 20
	recSQR  , recDCPL , recDPCT , recNULL, recNULL, recAVSZ3, recAVSZ4, recNULL, // 28
	recRTPT , recNULL , recNULL , recNULL, recNULL, recNULL , recNULL , recNULL, // 30
	recNULL , recNULL , recNULL , recNULL, recNULL, recGPF  , recGPL  , recNCCT  // 38
};

static void (*recCP2BSC[32])(struct psxCP2Regs *regs) = {
	recMFC2_T, recNULL, recCFC2_T, recNULL, recMTC2_T, recNULL, recCTC2_T, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL,
	recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL, recNULL
};

#ifdef __WARPOS__
int wos_vlc_match(u32 pc);
int wos_stnext_match(u32 pc);
int wos_gpuqueue_match(u32 pc);
void wos_gpuqueue_poll(void);
int wos_randwait_match(u32 pc);
u32 wos_randwait_run(u32 budget);
void wos_stnext_poll(void);
u32 wos_vlc_run(u32 budget);
static void wos_vlc_block(void)
{
	/* instructions until the next event is due */
	s32 d = (s32)(wos_next_event - psxRegs.cycle);
	u32 budget = d > 0 ? (u32)d * 100 / cycleMult + 1 : 1;
	u32 t0 = wos_tb_lo();
	psxRegs.cycle += wos_vlc_run(budget) * cycleMult / 100;
	wos_prof_ticks[WOS_PROF_VLC] += wos_tb_lo() - t0;
}
/* SetEnv WSX_HYB lo-hi (hex PSX addresses): blocks starting in that range
 * run on the interpreter, to find translated code that goes wrong. */
static u32 wos_hyb_lo = 1, wos_hyb_hi;
static int wos_hyb_match(u32 pc)
{
	if (wos_hyb_lo == 1) {
		const char *v = wos_getenv("WSX_HYB");
		wos_hyb_lo = wos_hyb_hi = 0;
		if (v && *v) {
			char *e;
			wos_hyb_lo = strtoul(v, &e, 16);
			wos_hyb_hi = *e == '-' ? strtoul(e + 1, NULL, 16) : wos_hyb_lo;
			wos_log("[diag] blocks %08lx-%08lx on the interpreter",
			        (unsigned long)wos_hyb_lo, (unsigned long)wos_hyb_hi);
		}
	}
	return wos_hyb_hi && pc >= wos_hyb_lo && pc < wos_hyb_hi;
}
extern R3000Acpu psxInt;
static void wos_hyb_block(void)
{
	psxInt.ExecuteBlock(0);
}

static void wos_randwait_block(void)
{
	s32 d = (s32)(wos_next_event - psxRegs.cycle);
	u32 budget = d > 0 ? (u32)d * 100 / cycleMult + 1 : 1;
	psxRegs.cycle += wos_randwait_run(budget) * cycleMult / 100;
}
#endif

// added xjsxjs197 start
static void recRecompileInit()
{
    int i;
    memset(HWRegistersTmp, 0, sizeof(HWRegistersTmp));
	for (i=0; i<NUM_HW_REGISTERS; i++)
		HWRegistersTmp[i].code = cpuHWRegisters[NUM_HW_REGISTERS-i-1];

	// reserve the special psxReg register
	HWRegistersTmp[0].usage = HWUSAGE_SPECIAL | HWUSAGE_RESERVED | HWUSAGE_HARDWIRED;
	HWRegistersTmp[0].private = PSXREGS;
	HWRegistersTmp[0].k = (u32)&psxRegs;

	HWRegistersTmp[1].usage = HWUSAGE_SPECIAL | HWUSAGE_RESERVED | HWUSAGE_HARDWIRED;
	HWRegistersTmp[1].private = PSXMEM;
	HWRegistersTmp[1].k = (u32)&psxM;

	for (i=0; i<NUM_REGISTERS; i++) {
		iRegsTmp[i].state = ST_UNK;
		iRegsTmp[i].reg = -1;
	}
	iRegsTmp[0].k = 0;
	iRegsTmp[0].state = ST_CONST;
#ifdef __WARPOS__
	/* a block starts with each pinned register in its home, dirty: psxRegs
	 * may be behind, so the first flush before a C call stores it */
	wos_pin_setup();
	for (i = 0; i < wos_pin_n; i++) {
		int r = wos_pin_reg[i], h;
		for (h = 0; h < NUM_HW_REGISTERS && HWRegistersTmp[h].code != 29 - i; h++)
			;
		HWRegistersTmp[h].pin = r;
		HWRegistersTmp[h].usage = HWUSAGE_PSXREG | HWUSAGE_WRITE;
		HWRegistersTmp[h].flush = FlushPsxReg32;
		HWRegistersTmp[h].private = r;
		iRegsTmp[r].reg = h;
		iRegsTmp[r].state = ST_MAPPED;
	}
#endif
}
// added xjsxjs197 end

__inline static void recRecompile() {
	u32 *ptr;
	int i;
	int ended = 0;

    // upd xjsxjs197 start
	cop2readypc = 0;
	idlecyclecount = 0;

	// initialize state variables
	UniqueRegAlloc = 1;
	HWRegUseCount = 0;
	DstCPUReg = -1;
//	memset(HWRegisters, 0, sizeof(HWRegisters));
//	for (i=0; i<NUM_HW_REGISTERS; i++)
//		HWRegisters[i].code = cpuHWRegisters[NUM_HW_REGISTERS-i-1];
//
//	// reserve the special psxReg register
//	HWRegisters[0].usage = HWUSAGE_SPECIAL | HWUSAGE_RESERVED | HWUSAGE_HARDWIRED;
//	HWRegisters[0].private = PSXREGS;
//	HWRegisters[0].k = (u32)&psxRegs;
//
//	HWRegisters[1].usage = HWUSAGE_SPECIAL | HWUSAGE_RESERVED | HWUSAGE_HARDWIRED;
//	HWRegisters[1].private = PSXMEM;
//	HWRegisters[1].k = (u32)&psxM;
    memcpy(HWRegisters, HWRegistersTmp, sizeof(HWRegisters));

	// reserve the special psxRegs.cycle register
	//HWRegisters[1].usage = HWUSAGE_SPECIAL | HWUSAGE_RESERVED | HWUSAGE_HARDWIRED;
	//HWRegisters[1].private = CYCLECOUNT;

	//memset(iRegs, 0, sizeof(iRegs));
//	for (i=0; i<NUM_REGISTERS; i++) {
//		iRegs[i].state = ST_UNK;
//		iRegs[i].reg = -1;
//	}
//	iRegs[0].k = 0;
//	iRegs[0].state = ST_CONST;
    memcpy(iRegs, iRegsTmp, sizeof(iRegs));
	// upd xjsxjs197 end

	/* if ppcPtr reached the mem limit reset whole mem */
	//if (((u32)ppcPtr - (u32)recMem) >= (RECMEM_SIZE - 0x10000)) // fix me. don't just assume 0x10000
	u32 maxAddr = (u32)recMem + (RECMEM_SIZE - 0x10000);
	if ((u32)ppcPtr >= maxAddr) { // fix me. don't just assume 0x10000
        #ifdef SHOW_DEBUG
        DEBUG_print("recRecompile Reset", DBG_CORE2);
        #endif // SHOW_DEBUG
		recReset();
	}
#ifdef TAG_CODE
	ppcAlign();
#endif
	ptr = ppcPtr;

	// tell the LUT where to find us
	PC_REC32(psxRegs.pc) = (u32)ppcPtr;
#if defined(__WARPOS__) && defined(WOS_PROFCPU)
	/* the block profile: each block counts its runs */
	int wos_bp = -1;
	if (wos_bprof_n < WOS_BPROF_N) {
		wos_bp = wos_bprof_n++;
		wos_bprof[wos_bp].pc = psxRegs.pc;
		wos_bprof[wos_bp].n = 0;
		LIW(11, (u32)&wos_bprof[wos_bp].n);
		LWZ(12, 0, 11);
		ADDI(12, 12, 1);
		STW(12, 0, 11);
	}
#endif

	pcold = pc = psxRegs.pc;
#ifdef __WARPOS__
	wos_slow_n = 0;
#endif

#ifdef __WARPOS__
	/* PsyQ's movie decoder: the block is a call to its C version
	 * (WarpOS/wos_vlc.c), which leaves the pc at the return address. */
	/* These helpers read psxRegs.pc, and a linked block end jumps in
	 * without storing it (wos_emit_block_exit): the block's own pc first.
	 * Without it Tekken 3's intro movie decoded nothing and the stale pc
	 * sent the game into its kernel's data. */
	if (wos_vlc_match(pc)) {
		LIW(PutHWRegSpecial(PSXPC), pc);
		FlushAllHWReg();
		CALLFunc((u32)wos_vlc_block);
		FlushAllHWReg();
		CALLFunc((u32)psxBranchTest);
		Return();
		branch = 1;
	}
	else if (wos_hyb_match(pc)) {
		LIW(PutHWRegSpecial(PSXPC), pc);
		FlushAllHWReg();
		CALLFunc((u32)wos_hyb_block);
		Return();
		branch = 1;
	}
	/* Tekken 3's wait for the vblank flag, as C up to the next event */
	else if (wos_randwait_match(pc)) {
		FlushAllHWReg();        /* it runs the loop on psxRegs.GPR */
		CALLFunc((u32)wos_randwait_block);
		FlushAllHWReg();
		CALLFunc((u32)psxBranchTest);
		Return();
		branch = 1;
	}
	else
#endif
	{
#ifdef __WARPOS__
	/* PsyQ's StGetNext: a poll for a movie frame that will fail again
	 * lets the time run on to the next event */
	if (wos_stnext_match(pc)) {
		FlushAllHWReg();        /* they read ra: pinned registers into psxRegs */
		CALLFunc((u32)wos_stnext_poll);
	}
	/* libgpu's queue dispatch, called while DMA2 is busy, the same way */
	else if (wos_gpuqueue_match(pc)) {
		FlushAllHWReg();
		CALLFunc((u32)wos_gpuqueue_poll);
	}
#endif
	//where did 500 come from?
	for (count=0; count<500;) {
        // upd xjsxjs197 start
		//char *p = (char *)PSXM(pc);
		u8 *p = PSXM(pc);
		if (p == NULL) recError();
		//psxRegs.code = SWAP32(*(u32 *)p);
		psxRegs.code = LOAD_SWAP32p(p);
		pc+=4; count++;
		recBSC[psxRegs.code>>26]();
        // upd xjsxjs197 end

		if (branch) {
			branch = 0;
			ended = 1;      /* the branch ended the block: no tail after it */
			break;
		}

		// added by xjsxjs197 start
		if ((u32)ppcPtr >= maxAddr)
        {
            #ifdef SHOW_DEBUG
            recError();
            sprintf(txtbuffer, "recRecompile overflow %d\n", (u32)ppcPtr - maxAddr);
            DEBUG_print(txtbuffer, DBG_CORE2);
            writeLogFile(txtbuffer);
            #endif // SHOW_DEBUG
            break;
        }
	}
	}
  /* the end of a block cut at 500 instructions (or by the code buffer's
   * limit); a block ended by a branch has jumped away on every path, and
   * this tail was unreachable code after it */
  if(!branch && !ended) {
	  iFlushRegs(pc);
	  LIW(PutHWRegSpecial(PSXPC), pc);
	  iRet();
  }
  branch = 0;
#ifdef __WARPOS__
  wos_emit_slow_paths();
#endif

  u32 endRange = (u32)(u8*)ppcPtr-(u32)(u8*)ptr;
#if defined(__WARPOS__) && defined(WOS_PROFCPU)
  if (wos_bp >= 0)
	wos_bprof[wos_bp].size = endRange / 4;
#endif
#ifdef __WARPOS__
  {   /* SetEnv WSX_BDUMP pc (hex): the block's MIPS words and its PPC code
       * into T:block.txt, to look at what the translation makes */
	static u32 dumppc = 1;
	if (dumppc == 1) {
		extern const char *wos_getenv(const char *name);
		const char *e = wos_getenv("WSX_BDUMP");
		dumppc = e ? (u32)strtoul(e, NULL, 16) : 0;
	}
	if (dumppc && pcold == dumppc) {
		FILE *f = fopen("T:block.txt", "w");
		if (f) {
			u32 a;
			fprintf(f, "mips %08x..%08x\n", (unsigned)pcold, (unsigned)pc);
			for (a = pcold; a < pc; a += 4)
				fprintf(f, "m %08x %08x\n", (unsigned)a, (unsigned)LOAD_SWAP32p(PSXM(a)));
			for (a = 0; a < endRange; a += 4)
				fprintf(f, "p %08x\n", (unsigned)((u32 *)ptr)[a / 4]);
			fclose(f);
		}
		dumppc = 0;
	}
  }
  wos_cache_flush_code((void*)ptr, endRange);
#else
  DCFlushRange((void*)ptr, endRange);
  ICInvalidateRange((void*)ptr, endRange);
#endif

#ifdef TAG_CODE
	sprintf((char *)ppcPtr, "PC=%08x", pcold);  //causes misalignment
	ppcPtr += strlen((char *)ppcPtr);
#endif

  #ifdef DISP_DEBUG
  dyna_used = ((u32)ppcPtr - (u32)recMem) >> 10;
  #endif // DISP_DEBUG
}


R3000Acpu psxRec = {
	recInit,
	recReset,
	recExecute,
	recExecuteBlock,
	recClear,
	recNotify,
	recApplyConfig,
	recShutdown
};
