#ifndef __DMP_PREFETCHER_H
#define __DMP_PREFETCHER_H

#include "core.h"
#include "prefetcher.h"

// Differential-Matching Prefetcher for indirect memory accesses
// (G. Fu et al., HPCA 2024).
//
// Sits at the L1 D-cache, watches demand accesses and the values they read, and
// pairs an index PC with a target PC by matching the differences of the index
// values against the differences of the target addresses. Detected pairs are
// then used to prefetch base + (index << shift) into the L2.
//
// Loaded values come from ShadowMemory, which recovers memory contents from the
// values recorded in the SIFT trace.
//
// Detection and prefetch generation are added in the next step; this stage only
// observes the streams so the plumbing can be checked.
class DmpPrefetcher : public Prefetcher
{
   public:
      DmpPrefetcher(String configName, core_id_t core_id, UInt32 shared_cores);

      virtual std::vector<IntPtr> getNextAddress(IntPtr current_address, Core::mem_op_t mem_op_type, IntPtr pc,
                                                 uint64_t uop_idx, core_id_t core_id);
      virtual void notifyAccess(IntPtr address, Core::mem_op_t mem_op_type, bool hit, IntPtr pc,
                                uint64_t uop_idx, SubsecondTime t_now);
      virtual void notifyPrefetchComplete(IntPtr address, SubsecondTime t_done);
      virtual std::vector<IntPtr> takePendingPrefetches(SubsecondTime t_now);

   private:
      const core_id_t m_core_id;
      const String m_config_name;

      // Plumbing self-test: queue the next line on every access, so the issue
      // path and the completion notification can be exercised without the
      // detection tables. Config: .../prefetcher/dmp/debug_next_line
      const bool m_debug_next_line;
      std::vector<IntPtr> m_pending;

      // Observation counters, reported as dmp.* statistics
      UInt64 m_accesses;
      UInt64 m_loads;
      UInt64 m_value_known;
      UInt64 m_value_unknown;
      UInt64 m_prefetches_completed;
      UInt64 m_line_values_known;
      UInt64 m_line_values_unknown;

      static const UInt32 LINE_SIZE = 64;
};

#endif // __DMP_PREFETCHER_H
