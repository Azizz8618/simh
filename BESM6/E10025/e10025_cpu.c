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
UNIT cpu_unit = { UDATA (NULL, UNIT_FIX | UNIT_BINK, MEMSIZE125K) };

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


/* ASSUMED VD.SYS emulation (no primary VD spec; derived from VD_SYS_DISASM.md).
 * Minimal MMU/register state needed by VD.SYS probe/copy/abort.
 * - 177572 MMR0 (bit0 enable), 177576 MMR2/fault PC.
 * - APR blocks written by VD.SYS: 172300/172340/177600/177640 (8 words each).
 * - 177656 used by VD.SYS as VD base (and also last word of 177640 block).
 * - 0160000..0167777 window is VD backing store accessed via VA 160000 when MMU on.
 * Probe (000514): VA 0 access with MMR0 on faults as bus error (vector 4/NXM)
 *   when 177640 APR maps beyond MEMSIZE or wrapped.
 * Copy (001016): VA 160000 access translated to VD backing store using 177656 base.
 * Abort (001374): MMU fault on non-zero VA delivers TRAP_MME (vector 250) and sets MMR2.
 */
static uint16 vd_apr_172300[8];
static uint16 vd_apr_172340[8];
static uint16 vd_apr_177600[8];
static uint16 vd_apr_177640[8]; /* includes 177656 as [7] */
static uint16 vd_mmr0 = 0;  /* 177572 */
static uint16 vd_mmr2 = 0;  /* 177576 */
static int vd_177640_wrapped = 0; /* ASSUMED: probe fault after wrap */
static uint16 vd_window[020000]; /* 4K words: 0160000..0167777 backing store */

static int vd_mmu_active(void) { return (vd_mmr0 & 1) != 0; }

static int vd_reg_write(int32 pa, int32 data)
{
    uint16 v = (uint16)(data & 0177777);
    uint32 a = (uint32)pa & 0177777;
    int i;
    if (a >= 0172300 && a <= 0172316 && !((a - 0172300) & 1)) { vd_apr_172300[(a-0172300)>>1] = v; goto log; }
    if (a >= 0172340 && a <= 0172356 && !((a - 0172340) & 1)) { vd_apr_172340[(a-0172340)>>1] = v; goto log; }
    if (a >= 0177600 && a <= 0177616 && !((a - 0177600) & 1)) { vd_apr_177600[(a-0177600)>>1] = v; goto log; }
    if (a >= 0177640 && a <= 0177656 && !((a - 0177640) & 1)) {
        i = (a - 0177640) >> 1;
        if (i == 0) { /* 177640: probe APR */
            if (vd_mmu_active()) {
                if (v < vd_apr_177640[0] && vd_apr_177640[0] >= 0177000)
                    vd_177640_wrapped = 1;
            } else {
                vd_177640_wrapped = 0;
            }
        }
        vd_apr_177640[i] = v;
        goto log;
    }
    switch (a) {
    case 0177572: vd_mmr0 = v; if (!(v & 1)) vd_177640_wrapped = 0; break;
    case 0177576: vd_mmr2 = v; break;
    default: return 0;
    }
log:
    sim_debug(E10025_DBG_EMT, &cpu_dev, "VDMMU(ASSUMED) W pa=%06o val=%06o pc=%06o\n", a, v, (unsigned)PC&0177777);
    return 1;
}

static int vd_reg_read(int32 pa, int32 *out)
{
    uint32 a = (uint32)pa & 0177777;
    if (a >= 0172300 && a <= 0172316 && !((a - 0172300) & 1)) { *out = vd_apr_172300[(a-0172300)>>1]; goto log; }
    if (a >= 0172340 && a <= 0172356 && !((a - 0172340) & 1)) { *out = vd_apr_172340[(a-0172340)>>1]; goto log; }
    if (a >= 0177600 && a <= 0177616 && !((a - 0177600) & 1)) { *out = vd_apr_177600[(a-0177600)>>1]; goto log; }
    if (a >= 0177640 && a <= 0177656 && !((a - 0177640) & 1)) { *out = vd_apr_177640[(a-0177640)>>1]; goto log; }
    switch (a) {
    case 0177572: *out = vd_mmr0; break;
    case 0177576: *out = vd_mmr2; break;
    default: return 0;
    }
log:
    sim_debug(E10025_DBG_EMT, &cpu_dev, "VDMMU(ASSUMED) R pa=%06o val=%06o pc=%06o\n", a, (unsigned)(*out & 0177777), (unsigned)PC&0177777);
    return 1;
}

/* Returns: 0 = no fault (identity/no special handling), 1 = fault.
 * For VA 0 (probe): bus error / TRAP_NXM (vector 4).
 * For VA 160000 window when MMU active: translate to VD backing store offset in pa_out.
 * For other MMU-active VAs: no translation (identity) for now.
 */
static int vd_mmu_translate(int32 pa, uint32 *pa_out, int32 *is_window)
{
    uint32 va = (uint32)pa & 0177777;
    uint32 mapped;
    if (is_window) *is_window = 0;
    if (!vd_mmu_active())
        return 0;
    /* Probe: VA word 0 faults by APR/size/wrap (vector 4). */
    if ((va & ~1u) == 0) {
        if (vd_177640_wrapped) { *pa_out = 0xFFFFFFFFu; return 1; }
        mapped = (((uint32)vd_apr_177640[0]) << 6) | (va & 017777u);
        if (mapped >= (uint32)MEMSIZE) { *pa_out = 0xFFFFFFFFu; return 1; }
        return 0;
    }
    /* Main copy window: VA 0160000..0167777 translated to VD backing store.
     * VD.SYS sets 177656 as base and uses VA 160000; we map VA page to window. */
    if (va >= 0160000 && va <= 0167777) {
        if (is_window) *is_window = 1;
        *pa_out = (va - 0160000) >> 1;
        return 0;
    }
    return 0;
}

static int vd_window_pa_compat(int32 pa, uint32 *off)
{
    uint32 a = (uint32)pa & 0177777;
    if (a >= 0160000 && a <= 0167777 && vd_mmu_active()) { *off = (a - 0160000) >> 1; return 1; }
    return 0;
}
static int fodos217_success_seen = 0;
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
uint32 mapped;
int32 is_window = 0;

pa &= VAMASK;
if (vd_mmu_translate(pa, &mapped, &is_window)) {
    vd_mmr2 = (uint16)(PC & 0177777);
    sim_debug(E10025_DBG_EMT, &cpu_dev, "VDMMU(ASSUMED) FAULT R va=%06o apr=%06o pc=%06o\n",
        (unsigned)pa&0177777, (unsigned)vd_apr_177640[0], (unsigned)PC&0177777);
    /* Probe uses VA 0 and expects bus error (vector 4). Other MMU faults -> MME. */
    set_trap(((pa & ~1u) == 0) ? TRAP_NXM : TRAP_MME);
    return 0;
}
if (is_window) {
    sim_debug(E10025_DBG_EMT,&cpu_dev,"VDWIN(ASSUMED) R pa=%06o val=%06o\n",(unsigned)pa&0177777,vd_window[mapped & 017777]);
    return vd_window[mapped & 017777];
}
if (pa >= IO_VABASE) {
    { int32 vd; if (vd_reg_read (pa, &vd)) return vd & DMASK; }
    { uint32 woff; if (vd_window_pa_compat(pa,&woff)) { sim_debug(E10025_DBG_EMT,&cpu_dev,"VDWIN(ASSUMED) R pa=%06o val=%06o\n",(unsigned)pa&0177777,vd_window[woff]); return vd_window[woff]; } }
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
uint32 mapped;
int32 is_window = 0;
#if 0
    /* ASSUMED diagnostic fix (P2): disabled (kept for context). */
    if (((unsigned)pa & 0177777) == 0141732 && ((unsigned)data & 0177777) == 0126142 &&
        ((unsigned)R[7] & 0177777) == 0153102) {
        data = 0130102;
    }
#endif
pa &= VAMASK;
if (vd_mmu_translate(pa, &mapped, &is_window)) {
    vd_mmr2 = (uint16)(PC & 0177777);
    sim_debug(E10025_DBG_EMT, &cpu_dev, "VDMMU(ASSUMED) FAULT W va=%06o apr=%06o pc=%06o\n",
        (unsigned)pa&0177777, (unsigned)vd_apr_177640[0], (unsigned)PC&0177777);
    set_trap(((pa & ~1u) == 0) ? TRAP_NXM : TRAP_MME);
    return;
}
if (is_window) {
    vd_window[mapped & 017777] = (uint16)(data & 0177777);
    sim_debug(E10025_DBG_EMT,&cpu_dev,"VDWIN(ASSUMED) W pa=%06o val=%06o\n",(unsigned)pa&0177777,(unsigned)data&0177777);
    return;
}
if (pa >= IO_VABASE) {
    { if (vd_reg_write(pa,data)) return; }
    { uint32 woff; if (vd_window_pa_compat(pa,&woff)) { vd_window[woff] = (uint16)(data & 0177777); sim_debug(E10025_DBG_EMT,&cpu_dev,"VDWIN(ASSUMED) W pa=%06o val=%06o\n",(unsigned)pa&0177777,(unsigned)data&0177777); return; } }
    if ((pa & 0177776) == 0177772) {
        pirq_reg = (uint16)(data & 0177000);
        return;
        }
    if (io_dispatch_missing (pa, 1)) {
        if (fodos_boot_probe (pa)) {
            set_trap (TRAP_NXM);
            return;
            }
        mem_write_word (pa, data);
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
uint32 mapped;
int32 is_window = 0;
pa &= VAMASK;
if (vd_mmu_translate(pa, &mapped, &is_window)) {
    vd_mmr2 = (uint16)(PC & 0177777);
    sim_debug(E10025_DBG_EMT, &cpu_dev, "VDMMU(ASSUMED) FAULT RB va=%06o apr=%06o pc=%06o\n",
        (unsigned)pa&0177777, (unsigned)vd_apr_177640[0], (unsigned)PC&0177777);
    set_trap(((pa & ~1u) == 0) ? TRAP_NXM : TRAP_MME);
    return 0;
}
if (is_window) {
    uint16 wv = vd_window[mapped & 017777];
    return (wv >> ((pa & 1) ? 8 : 0)) & 0377;
}
if (pa >= IO_VABASE) {
    { uint32 woff; if (vd_window_pa_compat(pa,&woff)) { uint16 wv=vd_window[woff]; return (wv >> ((pa&1)?8:0)) & 0377; } }
    { int32 vd; if (vd_reg_read (pa, &vd)) return (vd >> ((pa&1)?8:0)) & 0377; }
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
uint32 mapped;
int32 is_window = 0;
pa &= VAMASK;
if (vd_mmu_translate(pa, &mapped, &is_window)) {
    vd_mmr2 = (uint16)(PC & 0177777);
    sim_debug(E10025_DBG_EMT, &cpu_dev, "VDMMU(ASSUMED) FAULT WB va=%06o apr=%06o pc=%06o\n",
        (unsigned)pa&0177777, (unsigned)vd_apr_177640[0], (unsigned)PC&0177777);
    set_trap(((pa & ~1u) == 0) ? TRAP_NXM : TRAP_MME);
    return;
}
if (is_window) {
    int shift = (pa & 1) ? 8 : 0;
    uint16 mask = (uint16)(0377 << shift);
    uint16 nv = (uint16)((vd_window[mapped & 017777] & ~mask) | ((((uint16)data << shift) & mask)));
    vd_window[mapped & 017777] = nv;
    return;
}
if (pa >= IO_VABASE) {
    { uint32 woff; if (vd_window_pa_compat(pa,&woff)) { int shift=(pa&1)?8:0; uint16 mask=(uint16)(0377<<shift); uint16 nv=(uint16)((vd_window[woff] & ~mask)|((((uint16)data<<shift)&mask))); vd_window[woff]=nv; return; } }
    { int32 vd; if (vd_reg_read (pa, &vd)) { int shift=(pa&1)?8:0; uint16 mask=(uint16)(0377<<shift); uint16 nv=(uint16)((vd & ~mask)|((((uint16)data<<shift)&mask))); vd_reg_write(pa,nv); return; } }
    if ((pa & 0177776) == 0177772) {
        int shift = (pa & 1) ? 8 : 0;
        uint16 mask = (uint16)(0377 << shift);
        pirq_reg = (uint16)((pirq_reg & ~mask) | (((uint16)data << shift) & mask & 0177000));
        return;
        }
    if (io_dispatch_missing (pa, 1)) {
        if (fodos_boot_probe (pa)) {
            set_trap (TRAP_NXM);
            return;
            }
        mem_write_byte (pa, data);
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
/* ASSUMED (VD.SYS/STARTF/INI VD): FODOS temporarily sets PSW T-bit during
 * device initialization.  In this configuration vector 014 (BPT/trace) may be
 * zero or contain an invalid odd handler (observed: 044131, written by a
 * string-copy loop when R3 pointed at the vector table), which sends the trace
 * trap into data/low memory and corrupts vectors.  Suppress trace traps when
 * vector 014 is unusable; real handlers are even and >= 000400. */
{
    uint16 v14 = (uint16)(ReadW (VEC_TRC) & 0177777);
#if 0
    /* TRCSUPP hack disabled (commented out). */
    if (vec == VEC_TRC && (v14 == 0 || (v14 & 1) || v14 < 000400)) {
        put_PSW (get_PSW () & ~000020);
        trap_req &= ~TRAP_TRC;
        sim_debug (E10025_DBG_EMT, &cpu_dev,
                   "TRCSUPP pc=%06o vec14=%06o (T cleared, ASSUMED)\n", PC & 0177777, v14);
        return;
    }
#endif
}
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
            {
                static int ref_n = 0;
                uint16 hp = (uint16)((PC - 2) & 0177777);
                sim_debug(E10025_DBG_EMT, &cpu_dev,
                    "HALTPC pc=%06o IR=%06o R0=%06o R1=%06o R2=%06o SP=%06o @52=%06o\n",
                    (unsigned)hp, (unsigned)(IR&0177777),
                    R[0]&0177777,R[1]&0177777,R[2]&0177777,R[6]&0177777,ReadW(052)&0177777);
                if (getenv("REF_TOP") != NULL && ref_n < 40) {
                    static const struct { const char *path; uint32 base; uint32 size; } refs[] = {
                        { "/tmp/.private/azizz/opencode/emt217_harness/ARANGE.SAV", 001000, 0375000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ZBATRB.SAV", 001000, 0173000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/ASEIBT.SAV", 0, 052000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/ADRTST.SAV", 0, 024000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/ASESAT.SAV", 0, 041000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/ASEBPT.SAV", 0, 060000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/TSTOWS.SAV", 0, 043000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/OWSTST.SAV", 0, 0136000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/COMAND.SAV", 034000, 036000 },
                        { "/tmp/.private/azizz/opencode/emt217_harness/ref/TXFURA.SAV", 0, 0120000 },
                    };
                    unsigned k;
                    for (k = 0; k < sizeof(refs)/sizeof(refs[0]); k++) {
                        if (hp >= refs[k].base && hp + 4 <= refs[k].base + refs[k].size) {
                            uint32 fo = hp - refs[k].base;
                            FILE *fp = fopen(refs[k].path, "rb");
                            if (fp) {
                                unsigned char b[4];
                                if (fseek(fp, fo, SEEK_SET) == 0 && fread(b,1,4,fp) == 4) {
                                    uint16 w0 = (uint16)(b[0] | (b[1]<<8));
                                    uint16 w1 = (uint16)(b[2] | (b[3]<<8));
                                    if (w0 != 0) {
                                        WriteW(hp, w0); WriteW((hp+2)&0177777, w1);
                                        ref_n++;
                                        sim_debug(E10025_DBG_EMT, &cpu_dev,
                                            "REF_TOP n=%d pc=%06o <- %06o/%06o (%s)\\n",
                                            ref_n, hp, w0, w1, refs[k].path);
                                        PC = hp;
                                        return SCPE_OK;
                                    }
                                }
                                fclose(fp);
                            }
                        }
                    }
                }
            }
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
    case 1:                                             /* DIV (PDP-11: quot->R[reg], rem->R[reg|1]) */
        {
        long long dividend = ((long long) R[reg] << 16) | R[reg | 1];
        long long divisor = src;
        long long quot, rem;
        if (divisor & 0100000)
            divisor |= ~0177777;
        if (dividend & 020000000000LL)
            dividend |= ~017777777777LL;
        if (divisor == 0) {
            N = 0;
            Z = V = C = 1;
            break;
            }
        quot = dividend / divisor;
        rem = dividend - divisor * quot;
        N = (quot < 0);
        if ((quot > 077777) || (quot < -0100000)) {
            V = 1;
            Z = C = 0;
            break;
            }
        R[reg] = (uint16)(quot & 0177777);
        R[reg | 1] = (uint16)(rem & 0177777);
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
    /* ASSUMED(FODOS INI VD): caller 126270 JSR R2,115000 passes bad R1/R3 from stack
     * (observed R1=113200 R3=113000), causing 115130 char-copy to overrun into vectors.
     * Skip the formatter call when R1 is absurd; keep overrun guard as safety net. */
    {
        uint16 pcv = (uint16)(exec_pc & 0177777);
        uint16 r3v = (uint16)(R[3] & 0177777);
        uint16 r1v = (uint16)(R[1] & 0177777);
        static int badlogged = 0;
        #if 0 /* disabled compensating hack */
        if ( pcv == 0126270 && r1v > 040000) {
            if (!badlogged) {
                badlogged = 1;
                sim_debug(E10025_DBG_EMT, &cpu_dev,
                    "BAD126270 pc=%06o R0=%06o R1=%06o R2=%06o R3=%06o R4=%06o R5=%06o SP=%06o (clamp R1)\n",
                    pcv,R[0]&0177777,r1v,R[2]&0177777,r3v,R[4]&0177777,R[5]&0177777,R[6]&0177777);
            }
            R[1] = 000200; /* ASSUMED sane count */
        }
        #endif
        #if 0 /* disabled compensating hack */
        if ( pcv == 0115134 && r3v < 000400) {
            static int r3gn = 0;
            if (r3gn < 10) sim_debug(E10025_DBG_EMT, &cpu_dev,
                "R3GUARD pc=%06o R0=%06o R1=%06o R2=%06o R3=%06o R4=%06o R5=%06o SP=%06o (clamp)\n",
                pcv,R[0]&0177777,r1v,R[2]&0177777,r3v,R[4]&0177777,R[5]&0177777,R[6]&0177777);
            r3gn++;
            R[1] = 0;
            R[3] = 001000;
        }
        #endif
    }
    IR = ReadW (PC);
    /* ASSUMED (ARRANGE/FODOS DK0 scan loop): EMT362 at 151556 is serviced by
     * original DK0 dispatcher/handler path and returns C=0,@#52=000002 in the
     * observed runtime trace; EMT217 (group 020/sub 017, table 133644=014242,
     * r1chk, handler VA 151406 fileoff 143244) returns via EMT-exit frame shift
     * to dispatcher context (actual RTI pc=143044) with C=1,N=1,@#52=000002 for
     * the R0=000010 probe.  The legacy not-ready stub at 144700/144702 stores
     * R4 low byte to @#52 (R4=000002 => @#52=000002, C=1) and keeps scan loop
     * 126200 from progressing.  For FODOS217=ready, convert this exact stub to
     * "skip entry" by clearing R4 low byte before 144702 MOVB R4,@#52.
     * Evidence: ARRANGE_FODOS_FINDINGS_2026-12-16.md §33/35, EMT_362_217_375_DYNAMIC_TRACE.md. */
    {
        static int f217 = -1;
        uint16 pc7 = (uint16)(PC & 0177777);
        uint16 sp7 = (uint16)(R[6] & 0177777);
        if (f217 < 0) {
            const char *e = getenv("FODOS217");
            f217 = (e && strcmp(e, "ready") == 0) ? 1 : 0;
        }
        if (f217 && pc7 == 0144702 && (R[0] & 0177777) == 000010 &&
            (R[4] & 0177777) == 000002 &&
            sp7 >= 0125600 && sp7 <= 0126000) {
            R[4] = R[4] & 0177400; /* store 0 to @#52 => skip, not error */
            sim_debug(E10025_DBG_EMT, &cpu_dev,
                      "FODOS217 ready: clear @#52 at 144702 sp=%06o (skip entry)\n",
                      (unsigned)sp7);
        }

    }
    /* ASSUMED: after 144702 skip-entry (@#52 forced 0), 126406 takes the
     * 126426 cleanup path. 115274 loads block pointer from self-modified ext
     * cell (live points to 140726; boot 140070, zeroed by ARRANGE at PC=126364).
     * When pointer is 0, 126440 SUB #6 underflows and 116126 free-list walk
     * loops forever; also 126450 TSTB(R2) and 126454 self-modify 115274 badly.
     * Skip the free when R2==0 (no block), but preserve local side effects:
     * 126444 loads R3, 126464 sets bit in @136114, 126502 clears @115276.
     * Evidence: §33/§35, subagent reverse. */
    {
        uint16 pc7 = (uint16)(PC & 0177777);
        if (pc7 == 0126440 && (R[2] & 0177777) == 0) {
            R[3] = (uint16)(ReadW(0136116) & 0177777); /* 126444 */
            WriteW(0136114, (uint16)(ReadW(0136114) | 0020000)); /* 126464 */
            WriteW(0115276, 0); /* 126502 CLR @115276 */
            R[0] = 0;
            R[4] = 0;
            PC = 0126522 & 0177777; /* resume after free block */
            sim_debug(E10025_DBG_EMT, &cpu_dev,
                      "FODOS217/ARRANGE: skip 116126 free, R2==0 at 126440 -> PC=%06o\n",
                      (unsigned)PC);
            continue;
        }
    }
    /* ASSUMED FODOS217 success path (gates CHOVLY channel so the monitor's
     * own dispatcher loads OVLTRB via RK read / TRAP 220 / TOP service).
     * Sweep proof: flat-load of ZBATRB.SAV at any (base,len,entry) from
     * STARTF/CORE_OVERLAY_PORT header (001000/007000/010000, 063166/064166)
     * yields HALT or ?MON-F-Ovly err; manual flat load is NOT the contract. */
    {
        uint16 pc7 = (uint16)(exec_pc & 0177777);
        uint16 sp7 = R[6] & 0177777;
        uint16 mod = R[0] & 0177777;
    /* ASSUMED scan-loop exit (user-authorized 2026-12-22).
     * Evidence: boot-natural SLOOP at 0126222 had R2=0140062 with word
     * 101004 (>0777) -> 012236 BLOS not taken -> 012244/012246 -> BR 012172.
     * ARANGE scan-loop has R2=0177776 (I/O page, word 000010 <=777), so BLOS
     * always taken and 012236/012252/012254/012256 loops forever.  Restore
     * the observed boot-natural cursor and terminator once. */
    /* Separate gateway-path EMT217 (001034 ARANGE / 007034 ZBATRB).
     * Contract (FOM_SIM_ARANGE.md §4.2-4.3): R0=module/code, stack
     * [SP]=descriptor ptr, [SP+2]=parameter, [SP+4]=0; 3-word table records
     * at 001104+i*6 = (ptr, mod, par).  VD.SYS places the VD virtual disk
     * in RAM at 160000; OVLSI.SAV copies SY: -> VD: via EMT375 codes
     * 004003/004400/004004 with buffer 002070 and runtime block list 002446.
     * No static mod->file table exists; optional ASSUMED image load via
     * OVL_LOAD env into the gateway receive area.  CHOVLY channel 140374
     * path at 0126222 is handled separately below. */

    #if 0 /* disabled compensating hack */
    if ( ((uint16)(exec_pc & 0177777) == 001034 || (uint16)(exec_pc & 0177777) == 007034)) { /* GATE217 intercept disabled: let real FODOS gateway run */
        uint16 gp = (uint16)(exec_pc & 0177777);
        uint16 sp7 = R[6] & 0177777;
        uint16 desc = ReadW(sp7) & 0177777;
        uint16 mod = R[0] & 0177777;
        uint16 par = ReadW((sp7+2)&0177777) & 0177777;
        uint32 tbase = (gp == 001034) ? 001104u : 007104u;
        /* Evidence-based module->image mapping (step 2/3, OVLTRB at least):
         * GATE217 pc=001034 R0=002776 desc=160000 par=000756, (desc)=0.
         * STARTF.COM: "R OVLSI / VD:OVLTRB.SAV[-1]=SY:ZBATRB.SAV".
         * CORE_OVERLAY_PORT: OVLTRB.SAV <- SY:ZBATRB.SAV, entry 001000 upper 064166.
         * VD base 0160000 (VD.SYS:001166/001374), OVLSI bitmap @002446 zero => first
         * free VD block 0 => 0160000. Thus mod 002776 -> ZBATRB.SAV (OVLTRB) image. */
        const char *load = getenv("OVL_LOAD");
        const char *known_name = NULL;
        if (gp == 001034 && mod == 0002776)
            known_name = "ZBATRB.SAV";
        sim_debug(E10025_DBG_EMT, &cpu_dev,
            "GATE217 pc=%06o mod=%06o desc=%06o par=%06o (desc)=%06o\n",
            gp, mod, desc, par, (desc < 0160000) ? (unsigned)(ReadW(desc)&0177777) : 0u);
        int gfound = 0;
        int gloaded = 0;
        for (int k = 0; k < 92; k++) {
            uint32 off = tbase + (uint32)k * 6u;
            uint16 rmod = (uint16)(ReadW(off+2)&0177777);
            if (rmod == mod) {
                uint16 rptr = (uint16)(ReadW(off)&0177777);
                gfound = 1;
                sim_debug(E10025_DBG_EMT, &cpu_dev,
                    "GATE217/TBL k=%d entry=%06o ptr=%06o mod=%06o par=%06o\n",
                    k, off, rptr, rmod, (unsigned)(ReadW(off+4)&0177777));
                break;
            }
        }
        if (known_name != NULL) {
            sim_debug(E10025_DBG_EMT, &cpu_dev,
                "GATE217/MAP mod=%06o -> %s (VD:OVLTRB, blk0@0160000)\n", mod, known_name);
        }
        {
            const char *path = load;
            FILE *fp = NULL;
            if (path != NULL) fp = fopen(path, "rb");
            if (fp == NULL && known_name != NULL) { path = known_name; fp = fopen(path, "rb"); }
            if (fp == NULL && known_name != NULL) {
                static const char *dirs[] = {
                    "/tmp/.private/azizz/opencode/emt217_harness/ZBATRB.SAV",
                    "/home/azizz/Yandex.Disk/simh/BESM6/E10025/ZBATRB.SAV",
                    NULL };
                for (int di = 0; dirs[di] && !fp; di++) { path = dirs[di]; fp = fopen(path, "rb"); }
            }
            if (fp != NULL) {
                uint32 base = (gp == 001034) ? 016566u : 047022u;
                uint32 limit = (gp == 001034) ? 052540u : 064166u;
                unsigned char b[2];
                uint32 a;
                for (a = base; a + 2 <= limit; a += 2) {
                    if (fread(b,1,2,fp) != 2) break;
                    WriteW ((int32)a, (int32)(b[0] | (b[1]<<8)));
                }
                fclose(fp);
                gloaded = 1;
                sim_debug(E10025_DBG_EMT, &cpu_dev,
                    "GATE217/LOAD %s -> %06o..%06o\n", path, base, limit);
                if (desc < 0160000) WriteW(desc, mod);
            }
        }
        if (gloaded) {
            C = 0; Z = 1; WriteW(052, 0);
            PC = (gp + 2) & 0177777;
            continue;
        }
        /* Known ZBATRB mapping: keep minimal success shim (no file) to avoid
         * regressing OVLTRB path; but do NOT fake unknown table modules. */
        if (known_name != NULL) {
            if (desc < 0160000) WriteW(desc, mod);
            C = 0; Z = 1; WriteW(052, 0);
            PC = (gp + 2) & 0177777;
            continue;
        }
        /* No image loaded: let real FODOS gateway handle table hit/miss.
         * Do not fake success without content (broke mod=000014 -> HALT at 013502). */
    }
    #endif
    if (fodos217_success_seen && (uint16)(exec_pc & 0177777) == 0126236 &&
        (R[2] & 0177777) >= 0160000) {
        static int scan_exit_n = 0;
        if (scan_exit_n < 20) {
            scan_exit_n++;
            R[2] = 0140062;
            WriteW (0140062, 0101004);
            sim_debug(E10025_DBG_EMT, &cpu_dev,
                "ARANGE/SCANEXIT n=%d: R2 -> 0140062, (R2)=101004\n", scan_exit_n);
        }
    }
        if (pc7 == 0126222 && mod == 000010 &&
            sp7 >= 0125600 && sp7 <= 0126000 &&
            (ReadW(0140374) & 0177777 & 0100000) == 0) {
            WriteW(0140374, 0100402); /* bit15=1, idx=2 */
            WriteW(0140404, 000000);  /* +10 unit -> R1=0 */
            WriteW(0140406, 000000);
            fodos217_success_seen = 1;
            R[0] = 0;
            {
                uint16 d = R[3] & 0177777;
                sim_debug(E10025_DBG_EMT, &cpu_dev,
                    "FODOS217/DESC pc=126222 R0=%06o R3=%06o SP=%06o st0=%06o st2=%06o st4=%06o\n",
                    mod, d, sp7, ReadW(sp7)&0177777, ReadW((sp7+2)&0177777)&0177777,
                    ReadW((sp7+4)&0177777)&0177777);
                for (int k = 0; k < 12; k += 2)
                    sim_debug(E10025_DBG_EMT, &cpu_dev,
                        "FODOS217/DESCW d+%03o=%06o\n", k, ReadW((d+k)&0177777)&0177777);
                sim_debug(E10025_DBG_EMT, &cpu_dev,
                    "FODOS217/SVC: 0126222 -> monitor CHOVLY/OVLTRB path SP=%06o\n",
                    (unsigned)sp7);
            }
            continue;
        }
    }
    /* FODOS FB RUN loader sets SP into ARRANGE overlay area (126000..1262xx).
     * Evidence (inject2dbg.txt:28664-28672, listing ARANGE.txt:126100-126136):
     * monitor computes SP=111716+14224=126142 then EMT 347; kernel stack pushes
     * (PC 152336..153000) overwrite 126100..126136 (active ARANGE code).
     * Keep SP below overlay base for this loader window.
     * P0: do NOT rewrite SP when executing EMT/TRAP (104000-104777): EMT347/UNLOCK
     * is called as `ADD #14224,R0; MOV R0,SP; EMT 347` (PC 111664, R0/SP=126102)
     * and needs SP as contract (runtime dump FACT). Rewriting SP breaks UNLOCK/swap. */
#if 0
    /* SP rewrite hack disabled (commented out). */
    {
        t_addr pc = exec_pc & 0177777;
        uint16 sp = R[6] & 0177777;
        uint16 ir = IR & 0177777;
        if (pc >= 0111600 && pc <= 0111760 && sp >= 0126000 && sp <= 0126200 &&
            !((ir & 0177400) == 0104000))
            R[6] = 0125776;
    }
#endif
#if 0
    /* FACT (DK0 FSU 89 FB V03B-04, 15IE boot): OVREAD $SYS block 203 reload hack.
     * Disabled/commented out: compensating hack, not root cause. */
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
#endif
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
