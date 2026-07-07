#include "simulator.h"
#include "gshare_branch_predictor.h"

GShareBranchPredictor::GShareBranchPredictor(String name, core_id_t core_id, UInt32 history_bits)
   : BranchPredictor(name, core_id)
   , m_mask((1u << history_bits) - 1)
   , m_ghr(0)
   , m_table(((size_t)1 << history_bits), 0)
{
}

GShareBranchPredictor::~GShareBranchPredictor()
{
}

bool GShareBranchPredictor::predict(bool indirect, bool is_conditional, IntPtr ip, IntPtr target)
{
   return m_table[index(ip)].predict();
}

void GShareBranchPredictor::update(bool predicted, bool actual, bool indirect, bool is_conditional, IntPtr ip, IntPtr target)
{
   updateCounters(predicted, actual);
   // train the counter at the current (predict-time) index, then shift history
   m_table[index(ip)].update(actual);
   if (is_conditional)
      m_ghr = ((m_ghr << 1) | (actual ? 1ULL : 0ULL)) & m_mask;
}
