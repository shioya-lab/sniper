#ifndef GSHARE_BRANCH_PREDICTOR_H
#define GSHARE_BRANCH_PREDICTOR_H

#include "branch_predictor.h"
#include "saturating_predictor.h"

#include <vector>

// Classic gshare predictor: a table of 2-bit saturating counters indexed by
// (branch PC) XOR (global branch history register). History captures
// correlation across recent conditional branches.
class GShareBranchPredictor : public BranchPredictor
{
public:
   GShareBranchPredictor(String name, core_id_t core_id, UInt32 history_bits);
   ~GShareBranchPredictor();

   bool predict(bool indirect, bool is_conditional, IntPtr ip, IntPtr target);
   void update(bool predicted, bool actual, bool indirect, bool is_conditional, IntPtr ip, IntPtr target);

private:
   UInt32 m_mask;                                   // (1<<history_bits)-1
   UInt64 m_ghr;                                    // global history register
   std::vector<SaturatingPredictor<2> > m_table;    // 2^history_bits counters

   // RV64GC: 2-byte aligned. Shift by 1 (drop always-zero bit0), preserving
   // 2-byte granularity so adjacent compressed branches don't alias. NOT >>2.
   inline UInt32 index(IntPtr ip) const { return (UInt32)(((ip >> 1) ^ m_ghr) & m_mask); }
};

#endif
