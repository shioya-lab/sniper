// sift2cbp.cc — Convert a Sniper SIFT trace into a CBP2025 (ramisheikh/cbp2025)
// branch-prediction trace (raw record stream; pipe through gzip to get the .gz
// the cbp simulator expects:  sift2cbp foo.sift | gzip > foo.gz).
//
// CBP2025 per-instruction record (lib/trace_reader.h, readInstr()):
//   PC                       u64
//   InstClass                u8
//   if load/store:
//     EffAddr                u64
//     AccessSize             u8
//     BaseUpdate             u8
//     if store: RegOffset    u8
//   if branch (is_br):
//     Taken                  u8
//     if Taken: Target       u64
//   NumInputRegs   u8 + that many u8 reg-ids
//   NumOutputRegs  u8 + that many u8 reg-ids
//   OutputRegValues: INT 8B each / SIMD 16B each
//
// We emit NumInputRegs = NumOutputRegs = 0 (no reg ids, no values). SIFT does
// NOT record architectural register values, so a value-based (data-dependent)
// trace is impossible from SIFT. This is fully sufficient for history-based
// branch predictors (TAGE-SC-L etc.), which is the intended use.
//
// Branch target = PC of the next executed instruction (resolved via 1-insn
// look-ahead). Unconditional control transfers are forced Taken=1 (the cbp
// reader asserts this).

#define __STDC_FORMAT_MACROS
#include "sift_reader.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cinttypes>  // PRIu64
#include <unistd.h>   // isatty

// ---- CBP2025 InstClass (lib/sim_common_structs.h) ----
enum CbpClass : uint8_t {
   ALU = 0, LOAD = 1, STORE = 2, COND_BR = 3, UNCOND_DIRECT = 4,
   UNCOND_INDIRECT = 5, FP = 6, SLOW_ALU = 7, UNDEF = 8,
   CALL_DIRECT = 9, CALL_INDIRECT = 10, RETURN = 11,
};

static inline bool is_branch_class(CbpClass c) {
   return c == COND_BR || c == UNCOND_DIRECT || c == UNCOND_INDIRECT ||
          c == CALL_DIRECT || c == CALL_INDIRECT || c == RETURN;
}

// RISC-V link registers: x1 (ra), x5 (t0/alt-link)
static inline bool is_link(uint32_t r) { return r == 1 || r == 5; }

// Classify a RISC-V instruction (RV64GCV) purely from its raw bytes (4-byte or
// compressed 2-byte). We do NOT gate on SIFT's is_branch, because Sniper's
// decoder does NOT mark direct unconditional jumps (jal/j, C.J) as branches —
// gating on is_branch would silently drop them and corrupt the global history
// the CBP predictor sees. `has_mem` (SIFT had a memory address) only
// disambiguates load-vs-nothing for odd cases. Non-control / non-mem -> ALU.
static CbpClass classify(const uint8_t* data, uint8_t size, bool has_mem)
{
   if (size >= 4) {
      uint32_t w = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                   ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
      uint32_t opc = w & 0x7f;
      if (opc == 0x63) return COND_BR;                    // BRANCH (beq/bne/...)
      if (opc == 0x6f) {                                  // JAL (incl. j = jal x0)
         uint32_t rd = (w >> 7) & 0x1f;
         return is_link(rd) ? CALL_DIRECT : UNCOND_DIRECT;
      }
      if (opc == 0x67) {                                  // JALR (jr/ret/call)
         uint32_t rd  = (w >> 7) & 0x1f;
         uint32_t rs1 = (w >> 15) & 0x1f;
         if (rd == 0 && is_link(rs1)) return RETURN;
         if (is_link(rd))            return CALL_INDIRECT;
         return UNCOND_INDIRECT;
      }
      if (opc == 0x03 || opc == 0x07) return LOAD;        // LOAD / LOAD-FP & vector
      if (opc == 0x23 || opc == 0x27) return STORE;       // STORE / STORE-FP & vector
      return ALU;
   }

   // Compressed (RVC, 2 byte) — RV64 quadrant semantics.
   uint16_t w = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
   uint32_t q  = w & 0x3;
   uint32_t f3 = (w >> 13) & 0x7;
   if (q == 1) {
      if (f3 == 5)            return UNCOND_DIRECT;        // C.J
      if (f3 == 6 || f3 == 7) return COND_BR;             // C.BEQZ / C.BNEZ
      // RV64: q1/f3==1 is C.ADDIW (not C.JAL) -> ALU
   } else if (q == 2) {
      if (f3 == 4) {                                      // C.JR/C.JALR/C.MV/C.ADD
         uint32_t rd_rs1 = (w >> 7) & 0x1f;               // rd/rs1
         uint32_t rs2    = (w >> 2) & 0x1f;
         uint32_t bit12  = (w >> 12) & 0x1;
         if (rs2 == 0 && rd_rs1 != 0) {                   // C.JR (bit12=0) / C.JALR (bit12=1)
            if (bit12 == 0) return is_link(rd_rs1) ? RETURN : UNCOND_INDIRECT;
            else            return CALL_INDIRECT;
         }
         // else C.MV / C.ADD -> ALU
      }
      if (f3 == 1 || f3 == 2 || f3 == 3) return LOAD;     // C.FLDSP/C.LWSP/C.LDSP
      if (f3 == 5 || f3 == 6 || f3 == 7) return STORE;    // C.FSDSP/C.SWSP/C.SDSP
   } else if (q == 0) {
      if (f3 == 1 || f3 == 2 || f3 == 3) return LOAD;     // C.FLD/C.LW/C.LD
      if (f3 == 5 || f3 == 6 || f3 == 7) return STORE;    // C.FSD/C.SW/C.SD
      // f3==0 = C.ADDI4SPN -> ALU
   }
   if (has_mem) return LOAD;                              // safety net for any missed mem op
   return ALU;
}

// ---- little-endian writers to stdout ----
static inline void wr_u8 (uint8_t  v) { fwrite(&v, 1, 1, stdout); }
static inline void wr_u64(uint64_t v) { fwrite(&v, 8, 1, stdout); }

// Buffered record (we hold one instruction to resolve a taken branch target
// = the next instruction's PC).
struct Rec {
   bool     valid = false;
   uint64_t pc = 0;
   CbpClass cls = ALU;
   uint64_t ea = 0;
   uint8_t  msize = 0;
   bool     taken = false;   // for branch classes
   // register structure (IDs are int-range 0-31 so output values are 8B; values
   // are written as 0 because SIFT has no architectural register values — this
   // is irrelevant to history-based branch predictors like TAGE-SC-L).
   uint8_t  nIn = 0,  in[2]  = {0,0};
   uint8_t  nOut = 0, out[1] = {0};
};

// Fill register structure to satisfy the cbp trace_reader assertions:
//   load  : >=1 output reg ; store : 0 output regs, >=1 input (base[+value]).
// For 4-byte insns we extract the real rd/rs1/rs2 (reduces false deps); for
// compressed mem ops we use fixed int-range dummy IDs (counts are what matter).
static void fill_regs(Rec& r, const uint8_t* data, uint8_t size)
{
   r.nIn = r.nOut = 0;
   if (size >= 4) {
      uint32_t w = (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
                   ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
      uint8_t rd  = (w >> 7) & 0x1f;
      uint8_t rs1 = (w >> 15) & 0x1f;
      uint8_t rs2 = (w >> 20) & 0x1f;
      if (r.cls == LOAD)  { r.nIn = 1; r.in[0] = rs1; r.nOut = 1; r.out[0] = rd; }
      else if (r.cls == STORE) { r.nIn = 2; r.in[0] = rs1; r.in[1] = rs2; r.nOut = 0; }
      return;
   }
   // compressed: use dummy int-range regs with correct counts
   if (r.cls == LOAD)       { r.nIn = 1; r.in[0] = 6; r.nOut = 1; r.out[0] = 5; }
   else if (r.cls == STORE) { r.nIn = 2; r.in[0] = 6; r.in[1] = 7; r.nOut = 0; }
}

static void emit(const Rec& r, uint64_t target)
{
   wr_u64(r.pc);
   wr_u8((uint8_t)r.cls);
   if (r.cls == LOAD || r.cls == STORE) {
      wr_u64(r.ea);
      wr_u8(r.msize ? r.msize : 1);
      wr_u8(0);                       // BaseUpdate = no
      if (r.cls == STORE) wr_u8(0);   // RegOffset = no
   }
   if (is_branch_class(r.cls)) {
      uint8_t taken = (r.cls == COND_BR) ? (r.taken ? 1 : 0) : 1; // uncond => taken
      wr_u8(taken);
      if (taken) wr_u64(target);      // target = next-insn PC
   }
   // Input regs
   wr_u8(r.nIn);
   for (uint8_t i = 0; i < r.nIn; ++i) wr_u8(r.in[i]);
   // Output regs + their (dummy 0) values (int reg => 8 bytes each)
   wr_u8(r.nOut);
   for (uint8_t i = 0; i < r.nOut; ++i) wr_u8(r.out[i]);
   for (uint8_t i = 0; i < r.nOut; ++i) wr_u64(0);
}

int main(int argc, char* argv[])
{
   if (argc < 2) {
      fprintf(stderr,
        "Usage: %s <in.sift>  > out.bin   (then: gzip out.bin)\n"
        "   or: %s <in.sift> | gzip > out.gz   (cbp wants a .gz)\n", argv[0], argv[0]);
      return 1;
   }
   if (isatty(fileno(stdout))) {
      fprintf(stderr, "refusing to write binary trace to a terminal; redirect or pipe to gzip.\n");
      return 1;
   }

   Sift::Reader reader(argv[1]);
   Sift::Instruction inst;
   Rec prev;
   uint64_t icount = 0;

   while (reader.Read(inst)) {
      uint64_t pc   = inst.sinst->addr;
      uint8_t  size = inst.sinst->size;
      bool has_mem  = inst.num_addresses > 0;
      CbpClass cls  = classify(inst.sinst->data, size, has_mem);

      // Flush the previously-buffered instruction, using this PC as its
      // (taken-)branch target.
      if (prev.valid) emit(prev, pc);

      prev.valid  = true;
      prev.pc     = pc;
      prev.cls    = cls;
      prev.ea     = has_mem ? inst.addresses[0] : 0;
      prev.msize  = size;                 // best-effort; not used by branch preds
      prev.taken  = inst.is_branch ? inst.taken : false;
      fill_regs(prev, inst.sinst->data, size);

      if ((++icount & 0xfffff) == 0)
         fprintf(stderr, "sift2cbp: %" PRIu64 " insns\r", icount);
   }
   // Last instruction: no successor; if it's a taken branch the target is
   // unknown -> use PC+size as a harmless placeholder.
   if (prev.valid) emit(prev, prev.pc + prev.msize);

   fprintf(stderr, "sift2cbp: done, %" PRIu64 " instructions\n", icount);
   return 0;
}
