#include "dmp_prefetcher.h"
#include "shadow_memory.h"
#include "simulator.h"
#include "config.hpp"
#include "stats.h"

DmpPrefetcher::DmpPrefetcher(String configName, core_id_t core_id, UInt32 shared_cores)
   : m_core_id(core_id)
   , m_config_name(configName)
   , m_debug_next_line(Sim()->getCfg()->getBoolDefault("perf_model/" + configName + "/prefetcher/dmp/debug_next_line", false))
   , m_accesses(0)
   , m_loads(0)
   , m_value_known(0)
   , m_value_unknown(0)
   , m_prefetches_completed(0)
   , m_line_values_known(0)
   , m_line_values_unknown(0)
{
   registerStatsMetric("dmp", core_id, "accesses", &m_accesses);
   registerStatsMetric("dmp", core_id, "loads", &m_loads);
   registerStatsMetric("dmp", core_id, "value-known", &m_value_known);
   registerStatsMetric("dmp", core_id, "value-unknown", &m_value_unknown);
   registerStatsMetric("dmp", core_id, "prefetches-completed", &m_prefetches_completed);
   registerStatsMetric("dmp", core_id, "line-values-known", &m_line_values_known);
   registerStatsMetric("dmp", core_id, "line-values-unknown", &m_line_values_unknown);
}

std::vector<IntPtr> DmpPrefetcher::getNextAddress(IntPtr current_address, Core::mem_op_t mem_op_type, IntPtr pc,
                                                  uint64_t uop_idx, core_id_t core_id)
{
   // DMP does not predict from the address stream; its prefetches are built
   // when an index line arrives (see notifyPrefetchComplete).
   return std::vector<IntPtr>();
}

void DmpPrefetcher::notifyAccess(IntPtr address, Core::mem_op_t mem_op_type, bool hit, IntPtr pc,
                                 uint64_t uop_idx, SubsecondTime t_now)
{
   m_accesses++;

   if (mem_op_type != Core::READ && mem_op_type != Core::READ_VEC)
      return;
   m_loads++;

   UInt64 value = 0;
   UInt8 size = 0;
   if (ShadowMemory::getInstance()->lookup(address, value, size))
      m_value_known++;
   else
      m_value_unknown++;

   if (m_debug_next_line && m_pending.size() < 16)
      m_pending.push_back((address & ~((IntPtr)LINE_SIZE - 1)) + LINE_SIZE);
}

void DmpPrefetcher::notifyPrefetchComplete(IntPtr address, SubsecondTime t_done)
{
   m_prefetches_completed++;

   // Contents of the arrived line: what an index prefetch would hand to the
   // address calculator. Counted here to show how much of it is recoverable.
   IntPtr line = address & ~((IntPtr)LINE_SIZE - 1);
   for (UInt32 offset = 0; offset < LINE_SIZE; offset += 4)
   {
      UInt64 value = 0;
      if (ShadowMemory::getInstance()->lookup(line + offset, 4, value))
         m_line_values_known++;
      else
         m_line_values_unknown++;
   }
}

std::vector<IntPtr> DmpPrefetcher::takePendingPrefetches(SubsecondTime t_now)
{
   std::vector<IntPtr> pending;
   pending.swap(m_pending);
   return pending;
}
