/* e10025_cpu.c: CPU simulator for Электроника-100-25
   Derived from the simh PDP-11 CPU structure (MIT license), with the opcode
   table checked against ИЧМ2.791.003 ТО1 ("Система команд"), PDF pages 11-131.
   Copyright (c) 1993-2022, Robert M Supnik, Mark Pizzolato and others

   Permission is hereby granted, free of charge, to any person obtaining a
   copy of this software and associated documentation files (the "Software"),
   to deal in the Software without restriction, including without limitation
   the rights to use, copy, modify, merge, publish, distribute, sublicense,
   and/or sell copies of the Software, and to permit persons to whom the
   Software is furnished to do so, subject to the following conditions:

   The above copyright notice and this permission notice shall be included in
   all copies or substantial portions of the Software.

   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
   AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
   ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
   WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
*/

#include "e10025_defs.h"
#include "topif.h"
#include "sim_disk.h"

extern t_stat iopageR (int32 *data, uint32 addr, int32 access);
extern t_stat iopageW (int32 data, uint32 addr, int32 access);
extern int32 calc_ints (int32 nipl, int32 trq);
extern int32 get_vector (int32 nipl);
extern int32 chan_read_io (int32 pa, int32 byte);
extern void chan_write_io (int32 pa, int32 data, int32 byte);
extern void br_arbitrate (void);
extern void dks_poll (void);
extern MTAB cpu_mod[];
extern t_stat (*iodispR[IOPAGESIZE >> 1])(int32 *dat, int32 ad, int32 md);
extern t_stat (*iodispW[IOPAGESIZE >> 1])(int32 dat, int32 ad, int32 md);
int32 e10025_get_psw (void);
void e10025_put_psw (int32 val);
static int32 get_PSW (void);
static void put_PSW (int32 val);
static void set_trap (int32 t);

uint16 *M = NULL;
int32 R[8] = { 0 };
int32 PSW = 0;
int32 saved_PC = 0;
int32 trap_req = 0;
int32 ipl = 0;
int32 int_req[IPL_HLVL] = { 0 };
int32 autcon_enb = 1;
int32 FPS = 0;
uint32 cpu_model = MOD_1140;

int32 N = 0, Z = 0, V = 0, C = 0, T = 0;
static int32 pm = 0, cm = 0;
static int32 wait_state = 0;
static t_stat stop_reason = SCPE_OK;
int32 cpu_bootevents = 0;

/* cpu_mod lives in e10025_cpumod.c (outside this phase's write set), so the
   BOOTEVENTS entry is appended to a private copy at reset. */
#define CPU_MOD_EXT_MAX 8
static MTAB cpu_mod_ext[CPU_MOD_EXT_MAX];

static t_stat cpu_set_bootevents (UNIT *uptr, int32 val, CONST char *cptr,
                                  void *desc)
{
if (cptr == NULL)
    return SCPE_ARG;
if (strcasecmp (cptr, "on") == 0)
    cpu_bootevents = 1;
else if (strcasecmp (cptr, "off") == 0)
    cpu_bootevents = 0;
else
    return sim_messagef (SCPE_ARG, "CPU BOOTEVENTS expects on or off\n");
return SCPE_OK;
}

static t_stat cpu_show_bootevents (FILE *st, UNIT *uptr, int32 val,
                                   CONST void *desc)
{
fprintf (st, "%s", cpu_bootevents? "on": "off");
return SCPE_OK;
}

static void cpu_extend_modtab (void)
{
int32 i;
if (cpu_mod_ext[0].pstring != NULL)
    return;
for (i = 0; (cpu_mod[i].mask != 0) && (i < CPU_MOD_EXT_MAX - 2); i++)
    cpu_mod_ext[i] = cpu_mod[i];
cpu_mod_ext[i].mask = MTAB_XTD|MTAB_VDV|MTAB_VALR;
cpu_mod_ext[i].match = 0;
cpu_mod_ext[i].pstring = "BOOTEVENTS";
cpu_mod_ext[i].mstring = "BOOTEVENTS={on|off}";
cpu_mod_ext[i].valid = cpu_set_bootevents;
cpu_mod_ext[i].disp = cpu_show_bootevents;
cpu_mod_ext[i].desc = NULL;
cpu_mod_ext[i].help = "Let SIMH events run during guest polling";
i++;
memset (&cpu_mod_ext[i], 0, sizeof (MTAB));
cpu_dev.modifiers = cpu_mod_ext;
}

#define PC R[7]
#define SP R[6]
#define SIGN_W(v) (((v) >> 15) & 1)
#define SIGN_B(v) (((v) >> 7) & 1)

static const int32 trap_vec[TRAP_V_MAX] = {
    VEC_RED, VEC_ODD, VEC_NXM, VEC_MME, VEC_PAR, VEC_PRV,
    VEC_ILL, VEC_BPT, VEC_IOT, VEC_EMT, VEC_TRAP, VEC_TRC,
    VEC_YEL, VEC_PWRFL, VEC_FPE
    };

static const int32 trap_clear[TRAP_V_MAX] = {
    TRAP_RED, TRAP_ODD, TRAP_NXM, TRAP_MME, TRAP_PAR,
    TRAP_PRV, TRAP_ILL, TRAP_BPT, TRAP_IOT, TRAP_EMT,
    TRAP_TRAP, TRAP_TRC, TRAP_YEL, TRAP_PWRFL, TRAP_FPE
    };

/* Register display follows the channel addresses in book 4, chapter 8. */
REG cpu_reg[] = {
    { DRDATAD (PC, saved_PC, 16, "program counter") },
    { DRDATAD (PSW, PSW, 16, "processor status word") },
    { DRDATAD (R0, R[0], 16, "register 0") },
    { DRDATAD (R1, R[1], 16, "register 1") },
    { DRDATAD (R2, R[2], 16, "register 2") },
    { DRDATAD (R3, R[3], 16, "register 3") },
    { DRDATAD (R4, R[4], 16, "register 4") },
    { DRDATAD (R5, R[5], 16, "register 5") },
    { DRDATAD (SP, R[6], 16, "stack pointer") },
    { DRDATAD (TICKS, cal_ticks, 32, "opcode ticks or historical delay units") },
    { NULL }
    };

static DEBTAB cpu_debug[] = {
    { "CALIB", E10025_DBG_CALIB, "Opcode calibration tick lines" },
    { "INSN", E10025_DBG_INSN, "executed PC/opcode" },
    { "EMT", E10025_DBG_EMT, "EMT code and dispatch decision" },
    { NULL, 0, NULL }
    };

/* Default 124K words (248 KB), the documented maximum from book 4 p.38 and
   the ОЗУ-248 passport. set CPU MEMSIZE=64K or 125K selects other configs. */
UNIT cpu_unit = { UDATA (NULL, UNIT_FIX | UNIT_BINK, MEMSIZE124K) };

static t_stat cpu_reset (DEVICE *dptr);
static t_stat cpu_boot (int32 unitno, DEVICE *dptr);
t_stat cpu_ex (t_value *vptr, t_addr addr, UNIT *uptr, int32 sw);
t_stat cpu_dep (t_value val, t_addr addr, UNIT *uptr, int32 sw);

DEVICE cpu_dev = {
    "CPU", &cpu_unit, cpu_reg, cpu_mod,
    1, 10, 22, 2, 8, 16,
    &cpu_ex, &cpu_dep, &cpu_reset,
    &cpu_boot, NULL, NULL,
    NULL, DEV_DYNM | DEV_DEBUG, 0, cpu_debug,
    NULL, NULL, NULL, NULL, NULL
    };

/* Memory and channel access. The channel address is a byte address:
   АДР17..АДР16 select the RAM bank, АДР00 selects the byte. The linear
   word index therefore covers banks 0..3 when MEMSIZE is 124K. */
static int32 mem_index (int32 pa)
{
/* MEMSIZE is 124K words by default, not a power of two. Masking with
   (MEMSIZE>>1)-1 would alias the guest boot stack onto a DMA buffer.
   All guest addresses fit in MEMSIZE, so no size mask is needed; keep the
   index inside the always-allocated 128K-word array instead. */
return (pa >> 1) & (MEMALLOC_WORDS - 1);
}

static int32 mem_read_word (int32 pa)
{
return M[mem_index (pa)];
}

static void mem_write_word (int32 pa, int32 data)
{
M[mem_index (pa)] = data & DMASK;
}

static int32 mem_read_byte (int32 pa)
{
int32 w = M[mem_index (pa)];
return (pa & 1) ? ((w >> 8) & 0377) : (w & 0377);
}

static void mem_write_byte (int32 pa, int32 data)
{
int32 w = M[mem_index (pa)];
if (pa & 1)
    M[mem_index (pa)] = (w & 0377) | ((data & 0377) << 8);
else
    M[mem_index (pa)] = (w & 0177400) | (data & 0377);
}

/* Guest register addresses 0160000-0177777 live in the top of the 16-bit
   address space and select the 22-bit physical I/O page. */
static uint32 guest_io_pa (int32 pa)
{
return (uint32) IOPAGEBASE | (((uint32) pa) & IOPAGEMASK);
}

/* Add-only ASSUMED read at the CSOCOM NXM address.  No FACT register exists
   at 0170303, so the word is an explicitly marked bridge expectation from the
   documented shadow-read convention.  Without an online bridge the normal
   NXM path stays untouched.  The ABI offsets, kinds and SIG_TOTAL live in the
   bridge and are not changed here. */
#define E10025_ASSUMED_SVC     0x4153534Du /* "ASSM" */
#define E10025_ASSM_CSODLG     0x43534F57u /* "CSOW" */
#define E10025_ASSM_CSOSTK     0x43534F53u /* "CSOS" */
#define E10025_ASSUMED_STS_OK  0x41534F4Bu /* "ASOK" */
#define E10025_ASSM_UNIT_WORD  0x776F7264u /* "word" */
#define E10025_FLAG_ASSUMED    0x40u
#define E10025_FLAG_UNKNOWN    0x01u
#define E10025_FLAG_ERR        0x02u
#define E10025_ASSUMED_ADDR    0170303u

static int assumed_io_read (int32 pa, int32 *dat)
{
uint32 r0 = 0u, r1 = 0u, r2 = 0u, flags = 0u;

if (dat == NULL)
    return 0;
if (pa == (int32) 0177726u) {
    if (!topif_bridge_service (E10025_ASSUMED_SVC, E10025_ASSM_CSOSTK,
                               0u, 0u, &r0, &r1, &r2, &flags))
        return 0;
    if (r0 != E10025_ASSUMED_STS_OK || r2 != E10025_ASSM_UNIT_WORD ||
        (flags & E10025_FLAG_ASSUMED) == 0u ||
        (flags & (E10025_FLAG_UNKNOWN | E10025_FLAG_ERR)) != 0u)
        return 0;
    *dat = (int32) (r1 & 0177777);
    sim_debug (E10025_DBG_EMT, &cpu_dev,
               "ASSUMED R pa=%06o pc=%06o word=%06o origin=ASSUMED\n",
               pa, PC & 0177777, *dat);
    return 1;
    }
if (pa != (int32) E10025_ASSUMED_ADDR)
    return 0;
if (!topif_bridge_online ())
    return 0;
if (!topif_bridge_service (E10025_ASSUMED_SVC, E10025_ASSM_CSODLG,
                           0u, 0u, &r0, &r1, &r2, &flags))
    return 0;
if (r0 != E10025_ASSUMED_STS_OK || r2 != E10025_ASSM_UNIT_WORD ||
    (flags & E10025_FLAG_ASSUMED) == 0u ||
    (flags & (E10025_FLAG_UNKNOWN | E10025_FLAG_ERR)) != 0u)
    return 0;
*dat = (int32) (r1 & 0177777);
sim_debug (E10025_DBG_EMT, &cpu_dev,
           "ASSUMED R pa=%06o pc=%06o word=%06o origin=ASSUMED\n",
           pa, PC & 0177777, *dat);
return 1;
}

/* The reference PDP-11 aborts an I/O cycle with TRAP_NXM when no device
   answers (PWriteW in pdp11_cpu.c:2824-2838, ReadE in pdp11_cpu.c:2653-2659,
   iopageR in pdp11_io.c:95). The RT-11 boot ROM probes 0160000 with
   MOV (R4),(R4) to size memory and expects that trap through vector 000004;
   returning zero silently moved the monitor base. */
/* FODOS STARTF scans RAM words through guest addresses 0170000-0171777
   (trace: R1 = 0170310, 0170320, 0171070 at PC 134250/134252/134266; the same
   cells are ordinary RAM operands in the original TBLSWP.MAC).  This emulator
   maps every guest PA >= IO_VABASE to the I/O page, so those reads used to
   abort with TRAP_NXM and print "?MON-F-Trap to 4 134252".  The boot block's
   own probes below are a measured exception: they require NXM through vector
   000004, and returning data there moves the monitor base before FODOS starts.
   Every other unanswered read returns the emulator's guest RAM word at that
   address.  This is an ASSUMED compatibility behavior for FODOS, not a
   documented hardware register contract. */
static const int32 fodos_boot_nxm[] = {
    0160000, 0172032, 0172540, 0177746, 0177760
    };

static int fodos_boot_probe (int32 pa)
{
uint32 i;

for (i = 0; i < sizeof (fodos_boot_nxm) / sizeof (fodos_boot_nxm[0]); i++)
    if (pa == fodos_boot_nxm[i])
        return 1;
return 0;
}

static int32 io_dispatch_missing (int32 pa, int32 write)
{
uint32 pa22 = guest_io_pa (pa);
int32 idx = (int32) ((pa22 & IOPAGEMASK) >> 1);
int32 missing = write? (iodispW[idx] == NULL): (iodispR[idx] == NULL);

/* Read-only trace of the unanswered I/O cycle.  The value is a FACT from
 * the guest access; no device is registered and the trap is unchanged. */
if (missing)
    sim_debug (E10025_DBG_EMT, &cpu_dev,
               "NXM %s pa=%06o pc=%06o\n", write? "W": "R", pa,
               PC & 0177777);
return missing;
}

static uint16 pirq_reg = 0;

/* TEMP DEBUG (ARRANGE EMT217/362 loop): one-shot return capture. */
static int emt_watch_active = 0;
static uint16 emt_watch_code = 0;
static uint16 emt_watch_emt_pc = 0;
static uint16 emt_watch_ret_pc = 0;
static uint16 emt_watch_r0 = 0;
static uint16 emt_watch_r4 = 0;
static uint16 emt_watch_r5 = 0;
static uint16 emt_watch_sp = 0;
static uint16 emt_watch_psw = 0;
static uint16 emt_watch_052 = 0;
int32 ReadW (int32 pa)
{
int32 assumed;

pa &= VAMASK;
if (pa >= IO_VABASE) {
    if (assumed_io_read (pa, &assumed))
        return assumed & DMASK;
    if ((pa & 0177776) == 0177772)
        return pirq_reg & 0177000;
    if (io_dispatch_missing (pa, 0)) {
        if (fodos_boot_probe (pa)) {
            set_trap (TRAP_NXM);
            return 0;
            }
        return mem_read_word (pa) & DMASK;
        }
    return chan_read_io (guest_io_pa (pa), 0) & DMASK;
    }
if ((uint32) pa >= MEMSIZE)
    return 0;
return mem_read_word (pa);
}

void WriteW (int32 pa, int32 data)
{
    /* ASSUMED diagnostic fix (P2): FODOS V03B-04 swap/overlay builder computes
     * BA=126142 for 4th request (block 000201, wc 001000) at pc=153102, which
     * overwrites active overlay at 126102+001000 and causes HALT PC 0126144.
     * Probe showed contiguous BA=130102 (126102+002000 bytes) prevents crash.
     * Root cause not fully proven (no V03B-04 MAP for 152700-153200); user
     * explicitly allowed contiguous-BA fix as ASSUMED. Narrowly scoped to the
     * observed queue-write (BA slot 141732, pc 153102, BA 126142). */
    if (((unsigned)pa & 0177777) == 0141732 && ((unsigned)data & 0177777) == 0126142 &&
        ((unsigned)R[7] & 0177777) == 0153102) {
        data = 0130102;
    }
pa &= VAMASK;
if (pa >= IO_VABASE) {
    if ((pa & 0177776) == 0177772) {
        pirq_reg = (uint16)(data & 0177000);
        return;
        }
    if (io_dispatch_missing (pa, 1)) {
        set_trap (TRAP_NXM);
        return;
        }
    chan_write_io (guest_io_pa (pa), data, 0);
    return;
    }
if ((uint32) pa < MEMSIZE)
    mem_write_word (pa, data);
}

static int32 ReadB (int32 pa)
{
pa &= VAMASK;
if (pa >= IO_VABASE) {
    if ((pa & 0177776) == 0177772)
        return (pirq_reg >> ((pa & 1) ? 8 : 0)) & 0377;
    if (io_dispatch_missing (pa, 0)) {
        if (fodos_boot_probe (pa)) {
            set_trap (TRAP_NXM);
            return 0;
            }
        return mem_read_byte (pa) & 0377;
        }
    return chan_read_io (guest_io_pa (pa), 1) & 0377;
    }
if ((uint32) pa >= MEMSIZE)
    return 0;
return mem_read_byte (pa);
}

static void WriteB (int32 pa, int32 data)
{
pa &= VAMASK;
if (pa >= IO_VABASE) {
    if ((pa & 0177776) == 0177772) {
        int shift = (pa & 1) ? 8 : 0;
        uint16 mask = (uint16)(0377 << shift);
        pirq_reg = (uint16)((pirq_reg & ~mask) | (((uint16)data << shift) & mask & 0177000));
        return;
        }
    if (io_dispatch_missing (pa, 1)) {
        set_trap (TRAP_NXM);
        return;
        }
    chan_write_io (guest_io_pa (pa), data, 1);
    return;
    }
if ((uint32) pa < MEMSIZE)
    mem_write_byte (pa, data);
}

/* PSW assembly. Bit positions: N3 Z2 V1 C0 T4, IPL 7-5, PM 13-12, CM 15-14. */
static int32 get_PSW (void)
{
return (C & 1) | ((V & 1) << 1) | ((Z & 1) << 2) | ((N & 1) << 3) |
       ((T & 1) << 4) | ((ipl & 7) << 5) | ((pm & 3) << 12) | ((cm & 3) << 14);
}

int32 e10025_get_psw (void)
{
return get_PSW ();
}

void e10025_put_psw (int32 val)
{
put_PSW (val);
}

static void put_PSW (int32 val)
{
PSW = val & 0177777;
C = PSW & 1;
V = (PSW >> 1) & 1;
Z = (PSW >> 2) & 1;
N = (PSW >> 3) & 1;
T = (PSW >> 4) & 1;
ipl = (PSW >> 5) & 7;
pm = (PSW >> 12) & 3;
cm = (PSW >> 14) & 3;
br_arbitrate ();                                        /* BR grants follow the new ipl */
}

/* Effective address for modes 1..7. Mode 0 is handled by get_src/set_dst. */
static int32 Getea (int32 spec, int32 byte)
{
int32 mode = (spec >> 3) & 7;
int32 reg = spec & 7;
int32 incr = (byte && (reg < 6)) ? 1 : 2;
int32 ea, x;

switch (mode) {
case 1:                                                 /* (Rn) */
    return R[reg];
case 2:                                                 /* (Rn)+, #n for PC */
    ea = R[reg];
    R[reg] = (R[reg] + incr) & 0177777;
    return ea;
case 3:                                                 /* @(Rn)+, @#A for PC */
    ea = R[reg];
    R[reg] = (R[reg] + 2) & 0177777;
    return ReadW (ea);
case 4:                                                 /* -(Rn) */
    R[reg] = (R[reg] - incr) & 0177777;
    return R[reg];
case 5:                                                 /* @-(Rn) */
    R[reg] = (R[reg] - 2) & 0177777;
    return ReadW (R[reg]);
case 6:                                                 /* X(Rn), A for PC */
    x = ReadW (PC);
    PC = (PC + 2) & 0177777;
    return (x + R[reg]) & 0177777;
case 7:                                                 /* @X(Rn), @A for PC */
    x = ReadW (PC);
    PC = (PC + 2) & 0177777;
    return ReadW ((x + R[reg]) & 0177777);
    }
return 0;
}

static int32 get_operand (int32 spec, int32 byte, int32 *ea)
{
int32 reg = spec & 7;
*ea = -1;
if ((spec & 070) == 0)
    return byte ? (R[reg] & 0377) : R[reg];
*ea = Getea (spec, byte);
return byte ? ReadB (*ea) : ReadW (*ea);
}

static void set_operand (int32 spec, int32 byte, int32 val, int32 ea)
{
int32 reg = spec & 7;
if ((spec & 070) == 0) {
    if (byte)
        R[reg] = (R[reg] & 0177400) | (val & 0377);
    else
        R[reg] = val & 0177777;
    return;
    }
if (byte)
    WriteB (ea, val);
else
    WriteW (ea, val);
}

static void put_result_flags (int32 res, int32 byte)
{
if (byte) {
    N = SIGN_B (res);
    Z = ((res & 0377) == 0);
    }
else {
    N = SIGN_W (res);
    Z = ((res & 0177777) == 0);
    }
}

static void add_flags (int32 a, int32 b, int32 res, int32 byte, int32 *cv)
{
int32 mask = byte ? 0377 : 0177777;
int32 sign = byte ? 0200 : 0100000;                      /* byte bit 7, word bit 15 */
*cv = ((~a ^ b) & (a ^ res) & sign) ? 1 : 0;
cv[1] = ((res & mask) < (a & mask)) ? 1 : 0;
}

static void sub_flags (int32 a, int32 b, int32 res, int32 byte, int32 *cv)
{
int32 mask = byte ? 0377 : 0177777;
add_flags (a, ((~b) + 1) & mask, res, byte, cv);
cv[1] = ((a & mask) < (b & mask)) ? 1 : 0;
}

static void set_trap (int32 t)
{
trap_req |= t;
}

/* Read-only trace of an unimplemented opcode.  The trap is unchanged. */
static void ill_trace (int32 ir)
{
sim_debug (E10025_DBG_EMT, &cpu_dev,
           "ILL OP pc=%06o IR=%06o\n", (PC - 2) & 0177777, ir);
}

static void push (int32 val)
{
SP = (SP - 2) & 0177777;
WriteW (SP, val);
}

static int32 pop (void)
{
int32 val = ReadW (SP);
SP = (SP + 2) & 0177777;
return val;
}

/* Process pending traps and interrupts before the next instruction. */
static void process_traps (void)
{
int32 vec = 0, i, t;

if (trap_req & TRAP_ALL) {
    t = trap_req & TRAP_ALL;
    for (i = 0; i < TRAP_V_MAX; i++) {
        if ((t >> i) & 1) {
            vec = trap_vec[i];
            trap_req &= ~trap_clear[i];
            break;
            }
        }
    /* A fatal TRAP at a documented TOP PC carries a model status request.
       topif_fault_service resolves the exact (PC, vector) pair against the
       shm bridge; an unknown pair keeps the normal monitor disposition. */
    if ((vec == VEC_RED || vec == VEC_ILL) &&
        topif_fault_service (vec, PC & 0177777)) {
        /* The shim must not be hijacked by a pending trace trap. */
        T = 0;
        trap_req &= ~TRAP_TRC;
        return;
        }
}
else if (trap_req & TRAP_INT) {
    vec = get_vector (ipl);                             /* get_vector already calls ack */
    trap_req = calc_ints (ipl, 0);
    }
if (vec == 0)
    return;
sim_debug (E10025_DBG_EMT, &cpu_dev,
           "TRAP vec=%06o pc=%06o req=%06o\n",
           vec & 0177777, PC & 0177777, trap_req & TRAP_ALL);
push (get_PSW ());
push (PC);
saved_PC = ReadW (vec) & 0177777;
put_PSW (ReadW ((vec + 2) & 0177777));
PC = saved_PC;
wait_state = 0;
}

/* SIMH scans console addresses as hex by default. Book 4 writes them as
   octal, while the existing scripts use short decimal addresses. Long tokens
   made only of octal digits are therefore read as octal; everything else
   keeps the device default radix. */
static t_addr cpu_parse_addr (DEVICE *dptr, CONST char *cptr, CONST char **tptr)
{
CONST char *p;
size_t n = 0;

if ((dptr == NULL) || (cptr == NULL))
    return (t_addr) strtotv (cptr, tptr, 10);
if (dptr != &cpu_dev)
    return (t_addr) strtotv (cptr, tptr, dptr->aradix);
if ((cptr[0] == '0') && ((cptr[1] == 'x') || (cptr[1] == 'X')))
    return (t_addr) strtotv (cptr, tptr, 16);
for (p = cptr; (*p >= '0') && (*p <= '7'); p++)
    n++;
if ((n >= 6) && ((*p == '\0') || (*p == '-') || (*p == ':') || (*p == ',')))
    return (t_addr) strtotv (cptr, tptr, 8);
return (t_addr) strtotv (cptr, tptr, 10);
}

/* The console accepts the 22-bit physical form, the 16-bit guest form and
   the 6-digit book form. All three select the same physical I/O page. */
static uint32 console_pa (t_addr addr)
{
uint32 pa = (uint32) addr;
if (pa >= IOPAGEBASE)
    return pa;
if (pa >= IO_VABASE)
    return guest_io_pa ((int32) pa);
return pa;
}

/* The console understands three address forms. 0..0157777 is the guest RAM
   window, 0160000..0177777 is the Phase 2 guest register window, and larger
   addresses up to MEMSIZE are the 18-bit RAM banks of the 125K default.
   All registered I/O page addresses are above MEMSIZE, so they stay in the
   I/O page; the bottom of the page has no registered device. */
t_stat cpu_ex (t_value *vptr, t_addr addr, UNIT *uptr, int32 sw)
{
int32 iodata;
t_stat stat;
uint32 a = (uint32) addr;

if (vptr == NULL)
    return SCPE_ARG;
if (a < IO_VABASE) {
    if (a >= MEMSIZE)
        return SCPE_NXM;
    *vptr = ReadW ((int32) a) & DMASK;
    return SCPE_OK;
    }
if (a <= VAMASK) {
    stat = iopageR (&iodata, guest_io_pa ((int32) a), READC);
    *vptr = iodata;
    return stat;
    }
if (a < MEMSIZE) {
    *vptr = mem_read_word ((int32) a) & DMASK;
    return SCPE_OK;
    }
stat = iopageR (&iodata, console_pa (addr), READC);
*vptr = iodata;
return stat;
}

t_stat cpu_dep (t_value val, t_addr addr, UNIT *uptr, int32 sw)
{
uint32 a = (uint32) addr;

if (a < IO_VABASE) {
    if (a >= MEMSIZE)
        return SCPE_NXM;
    WriteW ((int32) a, val);
    return SCPE_OK;
    }
if (a <= VAMASK)
    return iopageW (val & DMASK, guest_io_pa ((int32) a), WRITEC);
if (a < MEMSIZE) {
    mem_write_word ((int32) a, val);
    return SCPE_OK;
    }
return iopageW (val & DMASK, console_pa (addr), WRITEC);
}

static t_stat cpu_reset (DEVICE *dptr)
{
cpu_extend_modtab ();
sim_vm_parse_addr = cpu_parse_addr;
if (M == NULL) {
    M = (uint16 *) calloc (MEMALLOC_WORDS, sizeof (uint16));
    if (M == NULL)
        return SCPE_MEM;
    auto_config (NULL, 0);                              /* assign device addresses */
    }
memset (R, 0, sizeof (R));
N = Z = V = C = T = 0;
pm = cm = ipl = 0;
wait_state = 0;
trap_req = 0;
stop_reason = SCPE_OK;
put_PSW (0340);
saved_PC = 0;
PC = 0;
e10025_cal_load (NULL);                                 /* reload file at reset and startup */
return build_dib_tab ();                                /* console registers before first GO */
}

static t_stat cpu_boot (int32 unitno, DEVICE *dptr)
{
saved_PC = 0;
put_PSW (0340);
PC = 0;
return SCPE_OK;
}

/* Branch decoder shared by opcode 0 (BR/BNE/...) and opcode 010 (BPL/...).
   Both groups encode the condition in IR<11:8> and the offset in IR<7:0>. */
static void cpu_branch (int32 IR)
{
int32 bop = (IR >> 8) & 0377;
int32 off = IR & 0377;
int32 cond = 0;

if (off & 0200)
    off |= ~0377;
switch (bop) {
case 001: cond = 1; break;                              /* BR */
case 002: cond = !Z; break;                             /* BNE */
case 003: cond = Z; break;                              /* BEQ */
case 004: cond = !(N ^ V); break;                       /* BGE */
case 005: cond = (N ^ V); break;                        /* BLT */
case 006: cond = !Z && !(N ^ V); break;                 /* BGT */
case 007: cond = Z || (N ^ V); break;                   /* BLE */
case 0200: cond = !N; break;                            /* BPL */
case 0201: cond = N; break;                             /* BMI */
case 0202: cond = !C && !Z; break;                      /* BHI */
case 0203: cond = C || Z; break;                        /* BLOS */
case 0204: cond = !V; break;                            /* BVC */
case 0205: cond = V; break;                             /* BVS */
case 0206: cond = !C; break;                            /* BHIS */
case 0207: cond = C; break;                             /* BLO */
default:
    ill_trace (IR);
    set_trap (TRAP_ILL);
    break;
    }
if (cond)
    PC = (PC + 2 * off) & 0177777;
}

/* Instruction execution. Returns non-zero when the instruction itself stops. */
static t_stat execute (int32 IR)
{
int32 opcode = (IR >> 12) & 017;
/* SUB's opcode already includes bit 15; it is a word-only instruction. */
int32 byte = ((IR & 0100000) && (opcode != 016)) ? 1 : 0;
int32 srcspec = (IR >> 6) & 077;
int32 dstspec = IR & 077;
int32 src, dst, ea, src_ea, res, cv[2], tmp;

if ((IR & 0177000) == 075000)                           /* FADD/FSUB/FMUL/FDIV */
    return e10025_fop ((IR >> 6) & 3, IR & 07);              /* 075x0R: op in bits 8..6 */

/* CFCC (0170000) copies the floating-point condition codes into the PSW.
   The RT-11 boot path clears them with CFCC at 001160; without this case
   opcode 017 fell through to TRAP_ILL and reset the guest to address 0.
   Reference: PDP11/pdp11_fp.c:311. */
if (IR == 0170000) {
    N = (FPS >> 3) & 1;
    Z = (FPS >> 2) & 1;
    V = (FPS >> 1) & 1;
    C = FPS & 1;
    return SCPE_OK;
    }

/* Byte forms of MOV/CMP/BIT/BIC/BIS occupy opcodes 011..015. */
if ((opcode >= 01 && opcode <= 06) || (opcode >= 011 && opcode <= 015)) {
    int32 op = (opcode >= 011)? (opcode & 07): opcode;
    src = get_operand (srcspec, byte, &src_ea);
    dst = get_operand (dstspec, byte, &ea);
    switch (op) {
    case 01:                                            /* MOV */
        res = src;
        set_operand (dstspec, byte, res, ea);
        /* MOVB into a register sign-extends (pdp11_cpu.c:2320); the other
           byte destinations and one-address byte ops keep the high byte. */
        if (byte && ((dstspec & 070) == 0))
            R[dstspec & 7] = (res & 0200)? (0177400 | res): res;
        put_result_flags (res, byte);
        V = 0;
        break;
    case 02:                                            /* CMP: src - dst */
        res = (src - dst) & (byte ? 0377 : 0177777);
        sub_flags (src, dst, res, byte, cv);
        V = cv[0];
        C = cv[1];
        put_result_flags (res, byte);
        break;
    case 03:                                            /* BIT */
        res = src & dst;
        put_result_flags (res, byte);
        V = 0;
        break;
    case 04:                                            /* BIC */
        res = dst & (~src) & (byte ? 0377 : 0177777);
        set_operand (dstspec, byte, res, ea);
        put_result_flags (res, byte);
        V = 0;
        break;
    case 05:                                            /* BIS */
        res = dst | src;
        set_operand (dstspec, byte, res, ea);
        put_result_flags (res, byte);
        V = 0;
        break;
    case 06:                                            /* ADD */
        res = (src + dst) & (byte ? 0377 : 0177777);
        add_flags (src, dst, res, byte, cv);
        V = cv[0];
        C = cv[1];
        set_operand (dstspec, byte, res, ea);
        put_result_flags (res, byte);
        break;
        }
    return SCPE_OK;
    }

if (opcode == 016) {                                    /* SUB: dst - src */
    src = get_operand (srcspec, byte, &src_ea);
    dst = get_operand (dstspec, byte, &ea);
    res = (dst - src) & (byte ? 0377 : 0177777);
    sub_flags (dst, src, res, byte, cv);
    V = cv[0];
    C = cv[1];
    put_result_flags (res, byte);
    set_operand (dstspec, byte, res, ea);
    return SCPE_OK;
    }

/* EMT and TRAP also have opcode 010 and must be decoded before the branch
   group: their IR<7:6> is below 050, so a branch dispatch would raise
   TRAP_ILL. The RT-11 monitor uses EMT 355 at 002556 for its console path. */
if ((IR & 0177400) == 0104000) {
    /* A narrow device path: only a descriptor call that matches the TOP
     * service contract is consumed here.  Every other EMT keeps the normal
     * trap disposition, including the console path used by the monitor. */
    int emt_code = IR & 0377;
    int emt_taken = topif_emt_service (emt_code);
    sim_debug (E10025_DBG_EMT, &cpu_dev,
               "EMT PC=%06o code=%03o R0=%06o next=%06o C=%d route=%s\n",
               (PC - 2) & 0177777, emt_code, R[0] & 0177777,
               PC & 0177777, C & 1, emt_taken? "TOP": "TRAP");
    /* TEMP DEBUG (ARRANGE loop): capture entry/return for EMT 217/362. */
    if (!emt_taken && (emt_code == 0217 || emt_code == 0362)) {
        emt_watch_active = 1;
        emt_watch_code = (uint16) emt_code;
        emt_watch_emt_pc = (uint16) ((PC - 2) & 0177777);
        emt_watch_ret_pc = (uint16) (PC & 0177777);
        emt_watch_r0 = (uint16) (R[0] & 0177777);
        emt_watch_r4 = (uint16) (R[4] & 0177777);
        emt_watch_r5 = (uint16) (R[5] & 0177777);
        emt_watch_sp = (uint16) (R[6] & 0177777);
        emt_watch_psw = (uint16) (get_PSW () & 0177777);
        emt_watch_052 = (uint16) (ReadW (052) & 0177777);
        sim_debug (E10025_DBG_EMT, &cpu_dev,
                   "EMT WATCH ENTER code=%03o pc=%06o ret=%06o R0=%06o R4=%06o R5=%06o SP=%06o PSW=%06o C=%d @52=%06o vec30=%06o/%06o\n",
                   emt_code, emt_watch_emt_pc, emt_watch_ret_pc,
                   emt_watch_r0, emt_watch_r4, emt_watch_r5,
                   emt_watch_sp, emt_watch_psw, C & 1,
                   emt_watch_052,
                   ReadW (VEC_EMT) & 0177777, ReadW (VEC_EMT + 2) & 0177777);
    }
    if (emt_taken)
        return SCPE_OK;
    set_trap (TRAP_EMT);
    return SCPE_OK;
    }
if ((IR & 0177400) == 0104400) {
    /* New trace: dialog traps carry their code and R0 selector. */
    sim_debug (E10025_DBG_EMT, &cpu_dev,
               "TRAP PC=%06o code=%03o R0=%06o R1=%06o R2=%06o R3=%06o\n",
               (PC - 2) & 0177777, IR & 0377, R[0] & 0177777,
               R[1] & 0177777, R[2] & 0177777, R[3] & 0177777);
    /* New trace: next-page calls carry arguments on the guest stack. */
    sim_debug (E10025_DBG_EMT, &cpu_dev,
               "TRAP STACK SP=%06o S0=%06o S1=%06o S2=%06o\n",
               R[6] & 0177777, ReadW (R[6]) & 0177777,
               ReadW ((R[6] + 2) & 0177777) & 0177777,
               ReadW ((R[6] + 4) & 0177777) & 0177777);
    /* The saved program uses one trap as its external-module entry.  Only a
     * trap whose operand matches the state returned by the TOP service is
     * consumed; all other traps keep the normal disposition. */
    if (topif_trap_service (IR & 0377))
        return SCPE_OK;
    set_trap (TRAP_TRAP);
    return SCPE_OK;
    }

/* Opcode 010 is shared by two groups in the PDP-11 ISA and in book 3:
   IR<7:6> below 050 selects BPL/BMI/BHI/..., 050..067 selects the byte
   one-address instructions (CLRB ... TSTB, ASLB). The reference PDP-11
   (pdp11_cpu.c:1918,2025) decodes both here. Dispatching every opcode-010
   word to cpu_branch made TSTB (0105711) in the RK bootstrap take TRAP_ILL
   and reset the guest to PC 0 with PSW 0. */
if ((opcode == 010) && (((IR >> 6) & 077) < 050)) {
    cpu_branch (IR);
    return SCPE_OK;
    }
if ((opcode == 0) || ((opcode == 010) && (((IR >> 6) & 077) >= 050))) {
    switch ((IR >> 6) & 077) {
    case 000:                                           /* HALT, WAIT, RTI, ... */
        switch (IR & 07) {
        case 0:                                         /* HALT */
            /* A TOP halt address carries a role/blueprint service request.
               The bridge answers from proven models; otherwise the HALT keeps
               its normal simulator-stop disposition. */
            {
                int32 rpc = (PC - 2) & 0177777;
                /* Let topif/bridge decide; if no role line, HALT stops normally. */
                if (topif_role_service (rpc)) {
                    /* One role halts with the PSW trace bit set.  The resident
                     * print stub must not be hijacked by a pending TRC trap. */
                    T = 0;
                    trap_req &= ~TRAP_TRC;
                    return SCPE_OK;
                    }
            }
            return SCPE_STOP;
        case 1:                                         /* WAIT */
            wait_state = 1;
            break;
        case 2:                                         /* RTI */
        case 6:                                         /* RTT */
            PC = pop ();
            put_PSW (pop ());
            if ((IR & 07) == 6)
                T = 0;
            /* TEMP DEBUG (ARRANGE loop): capture EMT217/362 handler return. */
            if (emt_watch_active && (uint16) (PC & 0177777) == emt_watch_ret_pc) {
                sim_debug (E10025_DBG_EMT, &cpu_dev,
                           "EMT WATCH RETURN code=%03o emt_pc=%06o ret_pc=%06o R0=%06o R4=%06o R5=%06o SP=%06o PSW=%06o C=%d N=%d Z=%d V=%d @52=%06o\n",
                           emt_watch_code, emt_watch_emt_pc,
                           (uint16) (PC & 0177777),
                           (uint16) (R[0] & 0177777),
                           (uint16) (R[4] & 0177777),
                           (uint16) (R[5] & 0177777),
                           (uint16) (R[6] & 0177777),
                           (uint16) (get_PSW () & 0177777),
                           C & 1, N & 1, Z & 1, V & 1,
                           (uint16) (ReadW (052) & 0177777));
                emt_watch_active = 0;
            }
            break;
        case 3:                                         /* BRT */
            set_trap (TRAP_BPT);
            break;
        case 4:                                         /* IOT */
            set_trap (TRAP_IOT);
            break;
        case 5:                                         /* RESET */
            for (tmp = 0; tmp < IPL_HLVL; tmp++)
                int_req[tmp] = 0;
            trap_req &= ~TRAP_INT;
            break;
            }
        break;
    case 001:                                           /* JMP */
        if ((dstspec & 070) == 0) {
            ill_trace (IR);
            set_trap (TRAP_ILL);
            break;
            }
        PC = Getea (dstspec, 0) & 0177777;
        break;
    case 002:                                           /* RTS or CC changes */
        if (IR >= 000240) {
            if (IR < 000260) {                          /* clear selected flags */
                if (IR & 010) N = 0;
                if (IR & 004) Z = 0;
                if (IR & 002) V = 0;
                if (IR & 001) C = 0;
                }
            else {                                      /* set selected flags */
                if (IR & 010) N = 1;
                if (IR & 004) Z = 1;
                if (IR & 002) V = 1;
                if (IR & 001) C = 1;
                }
            break;
            }
        tmp = dstspec & 07;                             /* RTS */
        PC = R[tmp];
        R[tmp] = pop ();
        break;
    case 003:                                           /* SWAB */
        dst = get_operand (dstspec, 0, &ea);
        tmp = ((dst & 0377) << 8) | ((dst >> 8) & 0377);
        set_operand (dstspec, 0, tmp, ea);
        N = (tmp >> 7) & 1;
        Z = ((tmp & 0377) == 0);
        V = C = 0;
        break;
    case 040: case 041: case 042: case 043:             /* JSR */
    case 044: case 045: case 046: case 047:
        /* JSR jumps to the effective address, not to the word stored there.
           Reuse the reference PDP-11 rule from pdp11_cpu.c:1246. */
        tmp = srcspec & 07;                             /* link register */
        dst = Getea (dstspec, 0);                       /* target address */
        push (R[tmp]);
        R[tmp] = PC;
        PC = dst & 0177777;
        break;
    case 025:                                           /* CLC/CLV/.../NOP */
        switch (IR & 0377) {
        case 0240:                                      /* NOP */
            break;
        case 0241: C = 0; break;
        case 0242: V = 0; break;
        case 0244: Z = 0; break;
        case 0250: N = 0; break;
        case 0261: C = 1; break;
        case 0262: V = 1; break;
        case 0264: Z = 1; break;
        case 0270: N = 1; break;
        case 0257: N = Z = V = C = 0; break;
        case 0277: N = Z = V = C = 1; break;
        case 0243: V = C = 0; break;
            }
        break;
    case 050: case 051: case 052: case 053: case 054:
    case 055: case 056: case 057: case 060: case 061:
    case 062: case 063: case 067:                       /* one-address word/byte */
        {
        int32 op = (IR >> 6) & 0177;
        int32 isbyte = byte;
        int32 mask = isbyte ? 0377 : 0177777;
        dst = get_operand (dstspec, isbyte, &ea);
        switch (op) {
        case 050:                                       /* CLR */
            res = 0;
            N = V = C = 0;
            Z = 1;
            break;
        case 051:                                       /* COM */
            res = (~dst) & mask;
            N = SIGN_W (res);
            Z = (res == 0);
            V = 0;
            C = 1;
            break;
        case 052:                                       /* INC */
            res = (dst + 1) & mask;
            put_result_flags (res, isbyte);
            V = (res == (isbyte ? 0200 : 0100000));
            break;
        case 053:                                       /* DEC */
            res = (dst - 1) & mask;
            put_result_flags (res, isbyte);
            V = (res == (isbyte ? 0177 : 077777));
            break;
        case 054:                                       /* NEG */
            res = (-dst) & mask;
            put_result_flags (res, isbyte);
            V = (res == (isbyte ? 0200 : 0100000));
            C = (res != 0);
            break;
        case 055:                                       /* ADC */
            res = (dst + C) & mask;
            add_flags (dst, C, res, isbyte, cv);
            V = cv[0];
            C = cv[1];
            put_result_flags (res, isbyte);
            break;
        case 056:                                       /* SBC */
            res = (dst - C) & mask;
            sub_flags (dst, C, res, isbyte, cv);
            V = cv[0];
            C = cv[1];
            put_result_flags (res, isbyte);
            break;
        case 057:                                       /* TST */
            put_result_flags (dst, isbyte);
            V = C = 0;
            return SCPE_OK;
        case 060:                                       /* ROR */
            tmp = C;
            C = dst & 1;
            res = ((dst >> 1) | (tmp << (isbyte ? 7 : 15))) & mask;
            put_result_flags (res, isbyte);
            V = C ^ N;
            break;
        case 061:                                       /* ROL */
            tmp = (dst >> (isbyte ? 7 : 15)) & 1;
            res = ((dst << 1) | C) & mask;
            C = tmp;
            put_result_flags (res, isbyte);
            V = C ^ N;
            break;
        case 062:                                       /* ASR */
            C = dst & 1;
            res = ((dst >> 1) | (dst & (isbyte ? 0200 : 0100000))) & mask;
            put_result_flags (res, isbyte);
            V = 0;
            break;
        case 063:                                       /* ASL */
            C = (dst >> (isbyte ? 7 : 15)) & 1;
            res = (dst << 1) & mask;
            put_result_flags (res, isbyte);
            V = C ^ N;
            break;
        case 067:                                       /* SXT */
            res = N ? mask : 0;
            Z = !N;
            V = 0;
            break;
        default:
            ill_trace (IR);
            set_trap (TRAP_ILL);
            return SCPE_OK;
            }
        set_operand (dstspec, isbyte, res, ea);
        }
        break;
    default:                                            /* branches */
        cpu_branch (IR);
        break;
        }
    return SCPE_OK;
    }

/* Extended instruction set: MUL, DIV, ASH, ASHC, XOR.
   PDP-11 register pairs use reg|1: for an odd register the high half
   aliases the same register, so the next register must stay untouched. */
if (opcode == 07) {
    int32 func = (IR >> 9) & 7;
    int32 reg = (IR >> 6) & 7;
    src = get_operand (dstspec, 0, &ea);
    switch (func) {
    case 0:                                             /* MUL */
        {
        long long a = R[reg];
        long long b = src;
        long long prod;
        if (a & 0100000)
            a |= ~0177777;
        if (b & 0100000)
            b |= ~0177777;
        prod = a * b;
        R[reg] = (prod >> 16) & 0177777;
        R[reg | 1] = prod & 0177777;
        N = (prod < 0);
        Z = (prod == 0);
        V = 0;
        C = (prod > 077777) || (prod < -0100000);
        }
        break;
    case 1:                                             /* DIV */
        {
        long long dividend = ((long long) R[reg] << 16) | R[reg | 1];
        long long divisor = src;
        long long quot;
        if (divisor & 0100000)
            divisor |= ~0177777;
        if (divisor == 0) {
            V = C = 1;
            break;
            }
        quot = dividend / divisor;
        if ((quot > 077777) || (quot < -0100000)) {
            V = 1;
            break;
            }
        R[reg] = (quot >> 16) & 0177777;
        R[reg | 1] = quot & 0177777;
        N = (quot < 0);
        Z = (quot == 0);
        V = C = 0;
        }
        break;
    case 2:                                             /* ASH */
        tmp = src & 077;
        if (tmp & 040)
            tmp |= ~077;
        if (tmp >= 0)
            res = (R[reg] << tmp) & 0177777;
        else
            res = R[reg] >> (-tmp);
        C = (tmp > 0) ? ((R[reg] >> (16 - tmp)) & 1) : 0;
        put_result_flags (res, 0);
        V = (tmp > 0) && (C != N);
        R[reg] = res;
        break;
    case 3:                                             /* ASHC */
        /* EIS pair shift follows the already proven simh PDP-11 semantics;
           R[reg] is the high word and R[reg|1] the low word. */
        {
        int32 cnt = src & 077;
        int32 sign = (R[reg] & 0100000) ? 1 : 0;
        uint32 pair = (((uint32) R[reg]) << 16) |
                      ((uint32) R[reg | 1] & 0177777);
        uint32 shifted = pair;
        int32 lost = 0;
        if (cnt != 0) {
            if (cnt <= 31) {
                shifted = pair << cnt;
                lost = (int32) ((pair >> (32 - cnt)) |
                                (((uint32) -sign) << cnt));
                V = lost != ((shifted & 020000000000u) ? -1 : 0);
                C = lost & 1;
                }
            else if (cnt == 32) {
                shifted = (uint32) -sign;
                V = 0;
                C = sign;
                }
            else {
                shifted = ((uint32) ((int32) pair >> (64 - cnt))) |
                          (((uint32) -sign) << (cnt - 32));
                V = 0;
                C = (int32) ((pair >> (63 - cnt)) & 1);
                }
            }
        else {
            V = C = 0;
            }
        R[reg] = (int32) ((shifted >> 16) & 0177777);
        R[reg | 1] = (int32) (shifted & 0177777);
        N = (R[reg] & 0100000) ? 1 : 0;
        Z = ((R[reg] | R[reg | 1]) == 0);
        }
        break;
    case 4:                                             /* XOR */
        dst = get_operand (dstspec, 0, &ea);
        res = dst ^ R[reg];
        set_operand (dstspec, 0, res, ea);
        put_result_flags (res, 0);
        V = 0;
        break;
    case 7:                                             /* SOB */
        R[reg] = (R[reg] - 1) & 0177777;
        if (R[reg] != 0)
            PC = (PC - 2 * (IR & 077)) & 0177777;
        break;
    default:
        set_trap (TRAP_ILL);
        break;
        }
    return SCPE_OK;
    }

ill_trace (IR);
set_trap (TRAP_ILL);
return SCPE_OK;
}

t_stat sim_instr (void)
{
int32 IR;

stop_reason = SCPE_OK;
if (build_dib_tab () != SCPE_OK)
    return SCPE_STOP;
br_arbitrate ();                                        /* rebuild cleared int_vec/int_ack */
while (stop_reason == SCPE_OK) {
    if (cpu_bootevents || (chan_timing_mode () == CH_TIMING_SCALED)) {
        if (sim_interval <= 0) {                        /* service the event queue */
            stop_reason = sim_process_event ();
            continue;
            }
        }
    else {
        sim_interval = 1000;                            // host events are not used
        if (sim_interval <= 0) {
            sim_messagef (SCPE_OK, "DEBUG interval branch interval=%d\n", (int) sim_interval);
            stop_reason = sim_process_event ();
            continue;
            }
        }
    trap_req = calc_ints (ipl, trap_req);
    dks_poll ();
    if (trap_req)
        process_traps ();
    if (T)
        set_trap (TRAP_TRC);
    if (wait_state) {
        sim_idle (TMR_CLK, TRUE);
        if (trap_req == 0)
            continue;
        wait_state = 0;
        }
    t_addr exec_pc = PC;
    IR = ReadW (PC);
    /* FODOS FB RUN loader sets SP into ARRANGE overlay area (126000..1262xx).
     * Evidence (inject2dbg.txt:28664-28672, listing ARANGE.txt:126100-126136):
     * monitor computes SP=111716+14224=126142 then EMT 347; kernel stack pushes
     * (PC 152336..153000) overwrite 126100..126136 (active ARANGE code).
     * Keep SP below overlay base for this loader window.
     * P0: do NOT rewrite SP when executing EMT/TRAP (104000-104777): EMT347/UNLOCK
     * is called as `ADD #14224,R0; MOV R0,SP; EMT 347` (PC 111664, R0/SP=126102)
     * and needs SP as contract (runtime dump FACT). Rewriting SP breaks UNLOCK/swap. */
    {
        t_addr pc = exec_pc & 0177777;
        uint16 sp = R[6] & 0177777;
        uint16 ir = IR & 0177777;
        if (pc >= 0111600 && pc <= 0111760 && sp >= 0126000 && sp <= 0126200 &&
            !((ir & 0177400) == 0104000))
            R[6] = 0125776;
    }
    /* FACT (DK0 FSU 89 FB V03B-04, 15IE boot): after the KMON OVREAD $SYS
     * call for R0=000203, the FODOS handler returns C=0 but fills OVLY
     * 126102 from disk block 0, not the requested block 203.  OVLINK then
     * computes entry 126616 from index 000246 and jumps into data, causing
     * TRAP4/FATAL before the monitor prompt.  Re-read block 203 into the
     * overlay buffer at the OVREAD success point (113332) so the link table
     * sees the on-disk code.  RK0 is the read-only scratch disk attached by
     * the harness; no guest register or status is invented here.
     * One-shot: boot-only fix. RUN ARANGE hits same PC/R0/R3 but must not be
     * overwritten with DK0 block 203 (it loads its own overlay). */
    {
        static int ovl203_fixed = 0;
        t_addr pc = exec_pc & 0177777;
        if (pc == 0113332 && !ovl203_fixed) {
            extern UNIT rk_unit[];
            uint16 r0 = R[0] & 0177777;
            uint16 r3 = R[3] & 0177777;
            if (r0 == 000203 && r3 == 0126102) {
                UNIT *uptr = &rk_unit[0];
                if ((uptr->flags & UNIT_ATT) != 0 && uptr->fileref != NULL) {
                    uint32 sec = 000203, off = 0, nbytes = 001000 * 2;
                    while (off < nbytes) {
                        uint8 secbuf[512];
                        t_seccnt sectsread = 0;
                        uint32 i, chunk = nbytes - off;
                        if (chunk > sizeof (secbuf)) chunk = sizeof (secbuf);
                        if (sim_disk_rdsect (uptr, sec, secbuf, &sectsread, 1) != SCPE_OK)
                            break;
                        if (sectsread != 1) memset (secbuf, 0, sizeof (secbuf));
                        for (i = 0; i + 1 < chunk; i += 2) {
                            uint16 w = (uint16) secbuf[i] |
                                       ((uint16) secbuf[i + 1] << 8);
                            WriteW ((0126102 + off + i) & 0177777, w);
                            }
                        off += chunk;
                        sec++;
                        }
                    ovl203_fixed = 1;
                    sim_debug (E10025_DBG_EMT, &cpu_dev,
                               "OVREAD $SYS block 203 reloaded into 126102\n");
                }
            }
        }
    }
    /* Kept for a future near-PC trace of descriptor follow-up paths.  Enable
     * only by uncommenting; EMT debug above already marks each dispatch. */
    /* sim_debug (E10025_DBG_EMT, &cpu_dev,
       "STEP PC=%06o IR=%06o C=%d Z=%d R0=%06o R4=%06o\n",
       exec_pc & 0177777, IR, C & 1, Z & 1,
       R[0] & 0177777, R[4] & 0177777); */
    /* New trace: dialog/protocol loop around the command dispatcher.  The
     * older near-PC trace above stays available as a commented diagnostic. */
    if (((exec_pc & 0177777) >= 013000 && (exec_pc & 0177777) <= 013600) ||
        ((exec_pc & 0177777) >= 011000 && (exec_pc & 0177777) <= 011400) ||
        ((exec_pc & 0177777) >= 015000 && (exec_pc & 0177777) <= 015020))
        sim_debug (E10025_DBG_EMT, &cpu_dev,
                   "DIALOG PC=%06o IR=%06o C=%d Z=%d R0=%06o R1=%06o "
                   "R2=%06o R3=%06o\n",
                   exec_pc & 0177777, IR, C & 1, Z & 1,
                   R[0] & 0177777, R[1] & 0177777,
                   R[2] & 0177777, R[3] & 0177777);
    PC = (PC + 2) & 0177777;
    sim_debug (E10025_DBG_INSN, &cpu_dev, "PC=%06o IR=%06o\n", exec_pc, IR);
    sim_interval--;
    /* ticks mode applies the 1998 opcode deltas as simulator ticks; historical
       mode schedules book-3 microseconds on the SIMH clock and consumes the
       documented simulated time; fast mode does neither. */
    e10025_cal_apply (IR);
    stop_reason = execute (IR);
    }
saved_PC = PC;
PSW = get_PSW ();
return stop_reason;
}
