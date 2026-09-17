#ifndef PREFETCHER_H
#define PREFETCHER_H

#include "core.h"
#include "fixed_types.h"
#include "subsecond_time.h"

#include <vector>

class Prefetcher
{
   public:
      static Prefetcher* createPrefetcher(String type, String configName, core_id_t core_id, UInt32 shared_cores);

      virtual ~Prefetcher() {}

      virtual std::vector<IntPtr> getNextAddress(IntPtr current_address, Core::mem_op_t mem_op_type, IntPtr pc, uint64_t uop_idx, core_id_t core_id) = 0;

      // Every modeled demand access, whether it hit or missed, and whether or
      // not the prefetcher is trained on it. An indirect-access prefetcher needs
      // the full stream to pair index PCs with target PCs.
      virtual void notifyAccess(IntPtr address, Core::mem_op_t mem_op_type, bool hit, IntPtr pc, uint64_t uop_idx, SubsecondTime t_now) {}

      // A prefetch this prefetcher issued has arrived. Its contents can be used
      // to generate the next level of an indirect prefetch chain.
      virtual void notifyPrefetchComplete(IntPtr address, SubsecondTime t_done) {}

      // Addresses the prefetcher decided to fetch outside of getNextAddress()
      // (the indirect targets built from an arrived index line). Drained by the
      // cache controller and emptied by the call.
      virtual std::vector<IntPtr> takePendingPrefetches(SubsecondTime t_now) { return std::vector<IntPtr>(); }

      // Addresses to fetch into the *next* cache level instead of this one. DMP
      // puts its indirect targets in the L2 so they do not evict L1 lines.
      virtual std::vector<IntPtr> takeNextLevelPrefetches(SubsecondTime t_now) { return std::vector<IntPtr>(); }
};

#endif // PREFETCHER_H
