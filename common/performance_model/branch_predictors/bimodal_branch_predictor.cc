#include "simulator.h"
#include "bimodal_branch_predictor.h"

BimodalBranchPredictor::BimodalBranchPredictor(String name, core_id_t core_id, UInt32 entries)
   : BranchPredictor(name, core_id)
   , m_mask(entries - 1)
   , m_table(entries, 0)   // 2-bit counters, weakly-taken init (matches SimpleBimodalTable)
{
}

BimodalBranchPredictor::~BimodalBranchPredictor()
{
}

bool BimodalBranchPredictor::predict(bool indirect, bool is_conditional, IntPtr ip, IntPtr target)
{
   return m_table[index(ip)].predict();
}

void BimodalBranchPredictor::update(bool predicted, bool actual, bool indirect, bool is_conditional, IntPtr ip, IntPtr target)
{
   updateCounters(predicted, actual);
   m_table[index(ip)].update(actual);
}
