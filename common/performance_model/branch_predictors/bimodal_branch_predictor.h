#ifndef BIMODAL_BRANCH_PREDICTOR_H
#define BIMODAL_BRANCH_PREDICTOR_H

#include "branch_predictor.h"
#include "saturating_predictor.h"

#include <vector>

// Classic bimodal predictor: a table of 2-bit saturating counters indexed by
// the branch PC (low bits). No history. Baseline against gshare / TAGE-SC-L.
class BimodalBranchPredictor : public BranchPredictor
{
public:
   BimodalBranchPredictor(String name, core_id_t core_id, UInt32 entries);
   ~BimodalBranchPredictor();

   bool predict(bool indirect, bool is_conditional, IntPtr ip, IntPtr target);
   void update(bool predicted, bool actual, bool indirect, bool is_conditional, IntPtr ip, IntPtr target);

private:
   UInt32 m_mask;                                   // entries-1 (entries must be power of 2)
   std::vector<SaturatingPredictor<2> > m_table;

   // RV64GC: instructions are 2-byte aligned (compressed). Shift by 1 (drop the
   // always-zero bit0) so adjacent compressed branches don't alias. NOT >>2.
   inline UInt32 index(IntPtr ip) const { return (UInt32)((ip >> 1) & m_mask); }
};

#endif
