#include "dmp_prefetcher.h"
#include "shadow_memory.h"
#include "simulator.h"
#include "config.hpp"
#include "stats.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>

// Range lengths are binned the way the paper's Range Table is: 1-2, 3-4, ...,
// 19-20 and everything above (11 buckets).
static const UInt32 NUM_RANGE_BUCKETS = 11;

static UInt32 rangeBucket(UInt32 length)
{
   if (length == 0)
      return 0;
   if (length > 20)
      return NUM_RANGE_BUCKETS - 1;
   return (length - 1) / 2;
}

// Sniper's config has no integer default accessor
static UInt32 cfgInt(const String &path, UInt32 default_value)
{
   return Sim()->getCfg()->hasKey(path) ? (UInt32)Sim()->getCfg()->getInt(path) : default_value;
}

void DmpPrefetcher::Session::reset()
{
   state = FREE;
   index_pc = 0;
   target_pc = 0;
   candidates.clear();
   window_misses = 0;
   window_open = false;
   last_index_value = 0;
   have_index_value = false;
   index_size = 0;
   index_diffs.clear();
   last_index_line = 0;
   have_index_line = false;
   last_target_address = 0;
   last_raw_address = 0;
   last_target_size = 0;
   have_target_address = false;
   target_diffs.clear();
   current_range = 0;
   max_range = 0;
   attempts = 0;
   observed = 0;
}

void DmpPrefetcher::RtEntry::clear()
{
   target_pc = 0;
   for (UInt32 i = 0; i < RANGE_BUCKETS; i++)
      histogram[i] = 0;
   predicted = 1;
   current_range = 0;
   last_address = 0;
   element_size = 0;
   valid = false;
}

DmpPrefetcher::DmpPrefetcher(String configName, core_id_t core_id, UInt32 shared_cores)
   : m_core_id(core_id)
   , m_config_name(configName)
   , m_sample_window(cfgInt("perf_model/" + configName + "/prefetcher/dmp/sample_window", 64))
   , m_ics_candidates(cfgInt("perf_model/" + configName + "/prefetcher/dmp/ics_candidates", 16))
   , m_num_sessions(cfgInt("perf_model/" + configName + "/prefetcher/dmp/sessions", 4))
   , m_iq_entries(cfgInt("perf_model/" + configName + "/prefetcher/dmp/iq_entries", 8))
   , m_irt_entries(cfgInt("perf_model/" + configName + "/prefetcher/dmp/irt_entries", 15))
   , m_rt_entries(cfgInt("perf_model/" + configName + "/prefetcher/dmp/rt_entries", 4))
   , m_pshr_entries(cfgInt("perf_model/" + configName + "/prefetcher/dmp/pshr_entries", 12))
   // The paper keeps 8 index differences, which assumes a scalar machine where
   // one index load produces one value. A vector index load produces a whole
   // register worth of them (VLEN 1024 / 64-bit = 16 per instruction, i.e. two
   // cache lines), so an 8-entry window is already past the values the gather is
   // consuming by the time its own window fills. Hold a vector operation's worth
   // of history instead.
   , m_index_diff_len(cfgInt("perf_model/" + configName + "/prefetcher/dmp/index_diff_length", 64))
   , m_target_diff_len(cfgInt("perf_model/" + configName + "/prefetcher/dmp/target_diff_length", 3))
   , m_stride_entries(cfgInt("perf_model/" + configName + "/prefetcher/dmp/stride_entries", 64))
   , m_stride_degree(cfgInt("perf_model/" + configName + "/prefetcher/dmp/stride_degree", 4))
   , m_stride_confidence(cfgInt("perf_model/" + configName + "/prefetcher/dmp/stride_confidence", 2))
   , m_max_attempts(cfgInt("perf_model/" + configName + "/prefetcher/dmp/max_attempts", 4))
   , m_session_budget(cfgInt("perf_model/" + configName + "/prefetcher/dmp/session_budget", 200000))
   , m_debug_next_line(Sim()->getCfg()->getBoolDefault("perf_model/" + configName + "/prefetcher/dmp/debug_next_line", false))
   , m_debug(Sim()->getCfg()->getBoolDefault("perf_model/" + configName + "/prefetcher/dmp/debug", false))
   , m_debug_pc(cfgInt("perf_model/" + configName + "/prefetcher/dmp/debug_pc", 0))
   , m_stride(m_stride_entries)
   , m_iq(m_iq_entries)
   , m_sessions(m_num_sessions)
   , m_irt(m_irt_entries)
   , m_rt(m_rt_entries)
   , m_pshr(m_pshr_entries)
   , m_accesses(0)
   , m_loads(0)
   , m_value_known(0)
   , m_value_unknown(0)
   , m_prefetches_completed(0)
   , m_detections_started(0)
   , m_pairs_detected(0)
   , m_pairs_single(0)
   , m_pairs_ranged(0)
   , m_indirect_issued(0)
   , m_indirect_no_value(0)
   , m_stride_issued(0)
   , m_targets_selected(0)
   , m_match_attempts(0)
   , m_sessions_abandoned(0)
   , m_profile_dumped(false)
{
   registerStatsMetric("dmp", core_id, "accesses", &m_accesses);
   registerStatsMetric("dmp", core_id, "loads", &m_loads);
   registerStatsMetric("dmp", core_id, "value-known", &m_value_known);
   registerStatsMetric("dmp", core_id, "value-unknown", &m_value_unknown);
   registerStatsMetric("dmp", core_id, "prefetches-completed", &m_prefetches_completed);
   registerStatsMetric("dmp", core_id, "detections-started", &m_detections_started);
   registerStatsMetric("dmp", core_id, "pairs-detected", &m_pairs_detected);
   registerStatsMetric("dmp", core_id, "pairs-single", &m_pairs_single);
   registerStatsMetric("dmp", core_id, "pairs-ranged", &m_pairs_ranged);
   registerStatsMetric("dmp", core_id, "indirect-issued", &m_indirect_issued);
   registerStatsMetric("dmp", core_id, "indirect-no-value", &m_indirect_no_value);
   registerStatsMetric("dmp", core_id, "stride-issued", &m_stride_issued);
   registerStatsMetric("dmp", core_id, "targets-selected", &m_targets_selected);
   registerStatsMetric("dmp", core_id, "match-attempts", &m_match_attempts);
   registerStatsMetric("dmp", core_id, "sessions-abandoned", &m_sessions_abandoned);
}

// ---------------------------------------------------------------------------
// stride prefetcher: brings in the index stream, and nominates index PCs
// ---------------------------------------------------------------------------

void DmpPrefetcher::updateStride(IntPtr pc, IntPtr address, std::vector<IntPtr> &prefetches)
{
   UInt32 idx = (pc >> 2) % m_stride_entries;
   StrideEntry &e = m_stride[idx];

   if (!e.valid || e.pc != pc)
   {
      e.valid = true;
      e.pc = pc;
      e.last_address = address;
      e.last_prefetched_line = 0;
      e.stride = 0;
      e.confidence = 0;
      return;
   }

   SInt64 stride = (SInt64)address - (SInt64)e.last_address;
   e.last_address = address;

   if (stride == 0)
      return;

   if (stride == e.stride)
   {
      if (e.confidence < 7)
         e.confidence++;
   }
   else
   {
      e.stride = stride;
      e.confidence = 0;
      return;
   }

   if (e.confidence < m_stride_confidence)
      return;

   // A PC with a steady stride is a stream: the head of an indirection chain
   if (m_debug_pc && pc == m_debug_pc && !m_dbg_seen_stride)
   {
      printf("[DMPPC] %lx: stride detected (%ld), added to IQ\n", pc, e.stride);
      fflush(stdout);
      m_dbg_seen_stride = true;
   }
   addIndexPc(pc);

   // Issue once per cache line, not once per element: a 4-byte stride would
   // otherwise re-request the same lines sixteen times over.
   IntPtr current_line = address & ~((IntPtr)LINE_SIZE - 1);
   if (current_line == e.last_prefetched_line)
      return;
   e.last_prefetched_line = current_line;

   // Prefetch ahead in the index stream. These lines are what the indirect
   // detection later reads index values from.
   SInt32 irt_id = -1;
   for (UInt32 i = 0; i < m_irt.size(); i++)
      if (m_irt[i].valid && m_irt[i].index_pc == pc)
      {
         irt_id = i;
         break;
      }

   // Look ahead in whole cache lines: with a 4-byte stride, "address + 4" is the
   // line we are already reading, which would prefetch nothing.
   SInt64 step = e.stride;
   if (step > -(SInt64)LINE_SIZE && step < (SInt64)LINE_SIZE)
      step = (step > 0) ? (SInt64)LINE_SIZE : -(SInt64)LINE_SIZE;

   for (UInt32 d = 1; d <= m_stride_degree; d++)
   {
      IntPtr line = (IntPtr)((SInt64)current_line + (SInt64)d * step) & ~((IntPtr)LINE_SIZE - 1);
      prefetches.push_back(line);
      m_stride_issued++;
      recordIndexPrefetch(line, irt_id);
   }
}

void DmpPrefetcher::addIndexPc(IntPtr pc)
{
   for (UInt32 i = 0; i < m_iq.size(); i++)
      if (m_iq[i].valid && m_iq[i].pc == pc)
         return;

   // free slot, else the entry that has been tried most without matching
   SInt32 victim = -1;
   for (UInt32 i = 0; i < m_iq.size(); i++)
      if (!m_iq[i].valid)
      {
         victim = i;
         break;
      }
   if (victim < 0)
   {
      UInt32 worst = 0;
      for (UInt32 i = 0; i < m_iq.size(); i++)
         if (m_iq[i].matched == 0 && m_iq[i].tried >= worst)
         {
            worst = m_iq[i].tried;
            victim = i;
         }
      if (victim < 0)
         return;
   }

   m_iq[victim] = IqEntry();
   m_iq[victim].valid = true;
   m_iq[victim].pc = pc;
}

// Pick the index PC with the highest (matched + 1) / tried, i.e. untried PCs
// first, then the ones that already found pairs.
void DmpPrefetcher::scheduleDetection()
{
   for (UInt32 s = 0; s < m_sessions.size(); s++)
   {
      if (m_sessions[s].state != Session::FREE)
         continue;

      SInt32 best = -1;
      double best_score = -1.0;
      for (UInt32 i = 0; i < m_iq.size(); i++)
      {
         if (!m_iq[i].valid)
            continue;
         // already being detected?
         bool busy = false;
         for (UInt32 j = 0; j < m_sessions.size(); j++)
            if (m_sessions[j].state != Session::FREE && m_sessions[j].index_pc == m_iq[i].pc)
               busy = true;
         if (busy)
            continue;

         double score = m_iq[i].tried == 0 ? 1e9 : (double)(m_iq[i].matched + 1) / m_iq[i].tried;
         if (score > best_score)
         {
            best_score = score;
            best = i;
         }
      }

      if (best < 0)
         return;

      m_sessions[s].reset();
      m_sessions[s].state = Session::SELECTING;
      m_sessions[s].index_pc = m_iq[best].pc;
      m_detections_started++;
      if (m_debug_pc && m_iq[best].pc == m_debug_pc)
      {
         printf("[DMPPC] %lx: detection session started (#%" PRId64 ")\n", m_debug_pc, m_detections_started);
         fflush(stdout);
      }

      if (m_debug && m_detections_started <= 40)
      {
         printf("[DMP] detection %" PRId64 " on index_pc=%lx (tried=%u matched=%u) | IQ:",
                m_detections_started, m_iq[best].pc, m_iq[best].tried, m_iq[best].matched);
         for (UInt32 i = 0; i < m_iq.size(); i++)
            if (m_iq[i].valid)
               printf(" %lx(t%u,m%u)", m_iq[i].pc, m_iq[i].tried, m_iq[i].matched);
         printf("\n");
         fflush(stdout);
      }
   }
}

// ---------------------------------------------------------------------------
// detection
// ---------------------------------------------------------------------------

// Candidate selection: after an access by the index PC, watch the next
// sample_window cache misses and keep the PC that misses most often.
void DmpPrefetcher::observeForSelection(Session &s, IntPtr pc, IntPtr address, bool hit)
{
   if (pc == s.index_pc)
   {
      if (!s.window_open)
      {
         s.window_open = true;
         s.window_misses = 0;
      }
      return;
   }

   if (!s.window_open || hit)
      return;

   bool found = false;
   for (UInt32 i = 0; i < s.candidates.size(); i++)
      if (s.candidates[i].pc == pc)
      {
         s.candidates[i].misses++;
         found = true;
         break;
      }
   if (!found)
   {
      if (s.candidates.size() < m_ics_candidates)
      {
         Session::Candidate c = {pc, 1};
         s.candidates.push_back(c);
      }
      else
      {
         // keep the ones that miss most: a PC seen once should not lock a slot
         UInt32 weakest = 0;
         for (UInt32 i = 1; i < s.candidates.size(); i++)
            if (s.candidates[i].misses < s.candidates[weakest].misses)
               weakest = i;
         if (s.candidates[weakest].misses <= 1)
         {
            s.candidates[weakest].pc = pc;
            s.candidates[weakest].misses = 1;
         }
      }
   }

   s.window_misses++;
   if (s.window_misses < m_sample_window)
      return;

   s.window_open = false;

   UInt32 best_misses = 0;
   IntPtr best_pc = 0;
   for (UInt32 i = 0; i < s.candidates.size(); i++)
      if (s.candidates[i].misses > best_misses)
      {
         best_misses = s.candidates[i].misses;
         best_pc = s.candidates[i].pc;
      }

   const UInt32 min_misses = std::max<UInt32>(4, m_sample_window / 8);
   if (best_pc == 0 || best_pc == s.index_pc || best_misses < min_misses)
   {
      s.reset();
      return;
   }

   s.target_pc = best_pc;
   s.state = Session::COLLECTING;
   m_targets_selected++;
   if (m_debug_pc && s.index_pc == m_debug_pc)
   {
      printf("[DMPPC] %lx: target selected %lx (%u misses)\n", m_debug_pc, best_pc, best_misses);
      fflush(stdout);
   }
   for (UInt32 i = 0; i < m_iq.size(); i++)
      if (m_iq[i].valid && m_iq[i].pc == s.index_pc)
         m_iq[i].tried++;
   if (m_debug && m_targets_selected <= 40)
   {
      printf("[DMP] target selected for index_pc=%lx: target_pc=%lx (%u misses)\n",
             s.index_pc, best_pc, best_misses);
      fflush(stdout);
   }
   s.candidates.clear();
}

// Differential sequence collection for both PCs of the session.
void DmpPrefetcher::observeForCollection(Session &s, IntPtr pc, IntPtr address)
{
   if (pc == s.index_pc)
   {
      UInt64 value = 0;
      UInt8 size = 0;
      if (!ShadowMemory::getInstance()->lookup(address, value, size))
         return;

      // The paper's DMP snoops the L1D *response*, i.e. a whole cache line. That
      // matters on a vector machine: element accesses of one vector load that
      // fall in the same line are merged into a single access here, so taking
      // one value per access would drop 7 of every 8 indices and break the
      // correspondence with the target's addresses. Walk the arrived line
      // instead, once per line.
      IntPtr line = address & ~((IntPtr)LINE_SIZE - 1);
      if (s.have_index_line && line == s.last_index_line)
         return;
      s.last_index_line = line;
      s.have_index_line = true;
      s.index_size = size;

      for (UInt32 offset = 0; offset + size <= LINE_SIZE; offset += size)
      {
         UInt64 element = 0;
         if (!ShadowMemory::getInstance()->lookup(line + offset, size, element))
            continue;

         // repetition filter: drop repeats caused by re-executed (mispredicted) paths
         if (s.have_index_value && element == s.last_index_value)
            continue;

         if (s.have_index_value)
         {
            s.index_diffs.push_back((SInt64)element - (SInt64)s.last_index_value);
            while (s.index_diffs.size() > m_index_diff_len)
               s.index_diffs.pop_front();
         }
         s.last_index_value = element;
         s.have_index_value = true;
      }
      return;
   }

   if (pc != s.target_pc)
      return;

   // repetition filter
   if (s.have_target_address && address == s.last_raw_address)
      return;

   // range filter: consecutive addresses belong to one ranged access, only the
   // first one lines up with an index value
   UInt8 elem = s.index_size ? s.index_size : 8;
   if (s.have_target_address && address == s.last_raw_address + elem)
   {
      s.current_range++;
      if (s.current_range > s.max_range)
         s.max_range = s.current_range;
      s.last_raw_address = address;
      return;
   }

   s.current_range = 1;
   if (s.max_range == 0)
      s.max_range = 1;

   if (s.have_target_address)
   {
      s.target_diffs.push_back((SInt64)address - (SInt64)s.last_target_address);
      while (s.target_diffs.size() > m_target_diff_len)
         s.target_diffs.pop_front();
   }
   s.last_target_address = address;
   s.last_raw_address = address;
   s.have_target_address = true;

   if (s.target_diffs.size() >= m_target_diff_len)
   {
      if (differentialMatch(s))
      {
         s.reset();
         return;
      }

      // keep collecting with a fresh target window, but not forever
      s.target_diffs.clear();
      s.attempts++;
      if (s.attempts >= m_max_attempts)
      {
         m_sessions_abandoned++;
         s.reset();
      }
   }
}

// Slide the target address differences over the index value differences,
// shifting the target differences right by 0-3 bits (1/2/4/8 byte elements).
bool DmpPrefetcher::differentialMatch(Session &s)
{
   m_match_attempts++;

   if (m_debug_pc && s.index_pc == m_debug_pc && m_dbg_match_prints < 8)
   {
      printf("[DMPPC] %lx: match attempt vs %lx, index_size=%u index_diffs=%zu target_diffs:",
             m_debug_pc, s.target_pc, s.index_size, s.index_diffs.size());
      for (UInt32 i = 0; i < s.target_diffs.size(); i++)
         printf(" %ld", s.target_diffs[i]);
      printf(" | index_diffs:");
      for (UInt32 i = 0; i < s.index_diffs.size() && i < 8; i++)
         printf(" %ld", s.index_diffs[i]);
      printf("\n");
      fflush(stdout);
      m_dbg_match_prints++;
   }

   if (m_debug && m_match_attempts <= 20)
   {
      printf("[DMP] match attempt %" PRId64 ": index_pc=%lx target_pc=%lx index_size=%u\n",
             m_match_attempts, s.index_pc, s.target_pc, s.index_size);
      printf("[DMP]   index diffs:");
      for (UInt32 i = 0; i < s.index_diffs.size(); i++)
         printf(" %ld", s.index_diffs[i]);
      printf("\n[DMP]   target diffs:");
      for (UInt32 i = 0; i < s.target_diffs.size(); i++)
         printf(" %ld", s.target_diffs[i]);
      printf("\n");
      fflush(stdout);
   }

   if (s.index_diffs.size() < s.target_diffs.size())
      return false;

   const UInt32 tlen = s.target_diffs.size();
   for (UInt8 shift = 0; shift <= 3; shift++)
   {
      // a target difference must be an exact multiple of the element size
      bool aligned = true;
      for (UInt32 i = 0; i < tlen; i++)
         if ((s.target_diffs[i] & (((SInt64)1 << shift) - 1)) != 0)
         {
            aligned = false;
            break;
         }
      if (!aligned)
         continue;

      for (UInt32 start = 0; start + tlen <= s.index_diffs.size(); start++)
      {
         bool match = true;
         for (UInt32 i = 0; i < tlen; i++)
            if ((s.target_diffs[i] >> shift) != s.index_diffs[start + i])
            {
               match = false;
               break;
            }
         if (!match)
            continue;

         // Base address: walk back from the last observed index value to the
         // one that produced the last matched target address.
         SInt64 index_at_match = (SInt64)s.last_index_value;
         for (UInt32 i = start + tlen; i < s.index_diffs.size(); i++)
            index_at_match -= s.index_diffs[i];

         IrtEntry entry;
         entry.valid = true;
         entry.index_pc = s.index_pc;
         entry.target_pc = s.target_pc;
         entry.shift = shift;
         entry.index_size = s.index_size ? s.index_size : (1 << shift);
         entry.ranged = s.max_range > 1;
         entry.base = s.last_target_address - ((IntPtr)(index_at_match << shift));

         SInt32 rt_id = -1;
         if (entry.ranged)
            rt_id = allocateRt(s.target_pc, (UInt8)(1 << shift), s.max_range);
         entry.rt_id = rt_id;

         if (allocateIrt(entry) < 0)
            return false;

         if (m_debug)
         {
            printf("[DMP] pair detected: index_pc=%lx target_pc=%lx shift=%u base=%lx ranged=%d\n",
                   entry.index_pc, entry.target_pc, entry.shift, entry.base, (int)entry.ranged);
            fflush(stdout);
         }
         m_pairs_detected++;
         if (entry.ranged)
            m_pairs_ranged++;
         else
            m_pairs_single++;

         // credit the index PC, and let the target PC start its own detection
         // so that multi-level chains are found
         for (UInt32 i = 0; i < m_iq.size(); i++)
            if (m_iq[i].valid && m_iq[i].pc == s.index_pc)
               m_iq[i].matched++;
         addIndexPc(s.target_pc);

         return true;
      }
   }

   return false;
}

SInt32 DmpPrefetcher::allocateIrt(const IrtEntry &entry)
{
   for (UInt32 i = 0; i < m_irt.size(); i++)
      if (m_irt[i].valid && m_irt[i].index_pc == entry.index_pc && m_irt[i].target_pc == entry.target_pc)
      {
         m_irt[i] = entry;      // refresh base/shift
         return i;
      }

   for (UInt32 i = 0; i < m_irt.size(); i++)
      if (!m_irt[i].valid)
      {
         m_irt[i] = entry;
         return i;
      }

   return -1;   // table full: keep what is already there
}

SInt32 DmpPrefetcher::allocateRt(IntPtr target_pc, UInt8 element_size, UInt32 first_range)
{
   for (UInt32 i = 0; i < m_rt.size(); i++)
      if (m_rt[i].valid && m_rt[i].target_pc == target_pc)
         return i;

   for (UInt32 i = 0; i < m_rt.size(); i++)
      if (!m_rt[i].valid)
      {
         m_rt[i].clear();
         m_rt[i].valid = true;
         m_rt[i].target_pc = target_pc;
         m_rt[i].element_size = element_size;
         m_rt[i].histogram[rangeBucket(first_range)]++;
         m_rt[i].predicted = first_range;
         return i;
      }

   return -1;
}

// Keep the range length histogram of a detected ranged target PC up to date and
// predict with the most frequent length.
void DmpPrefetcher::updateRange(IntPtr pc, IntPtr address, UInt8 size)
{
   for (UInt32 i = 0; i < m_rt.size(); i++)
   {
      RtEntry &e = m_rt[i];
      if (!e.valid || e.target_pc != pc)
         continue;

      UInt8 elem = e.element_size ? e.element_size : size;
      if (e.current_range && address == e.last_address + elem)
      {
         e.current_range++;
      }
      else
      {
         if (e.current_range)
         {
            e.histogram[rangeBucket(e.current_range)]++;
            UInt32 best = 0, best_bucket = 0;
            for (UInt32 b = 0; b < RANGE_BUCKETS; b++)
               if (e.histogram[b] > best)
               {
                  best = e.histogram[b];
                  best_bucket = b;
               }
            e.predicted = best_bucket * 2 + 1;
         }
         e.current_range = 1;
      }
      e.last_address = address;
      return;
   }
}

// ---------------------------------------------------------------------------
// prefetch generation
// ---------------------------------------------------------------------------

void DmpPrefetcher::recordIndexPrefetch(IntPtr line, SInt32 irt_id)
{
   if (irt_id < 0)
      return;

   for (UInt32 i = 0; i < m_pshr.size(); i++)
      if (m_pshr[i].valid && m_pshr[i].address == line && m_pshr[i].irt_id == irt_id)
         return;

   static UInt32 next = 0;
   UInt32 slot = m_pshr.size();
   for (UInt32 i = 0; i < m_pshr.size(); i++)
      if (!m_pshr[i].valid)
      {
         slot = i;
         break;
      }
   if (slot == m_pshr.size())
   {
      slot = next % m_pshr.size();   // oldest first
      next++;
   }

   m_pshr[slot].valid = true;
   m_pshr[slot].address = line;
   m_pshr[slot].irt_id = irt_id;
}

// An index line has arrived: read its elements and turn them into target
// addresses base + (index << shift).
void DmpPrefetcher::generateIndirect(IntPtr line, SInt32 irt_id)
{
   if (irt_id < 0 || (UInt32)irt_id >= m_irt.size() || !m_irt[irt_id].valid)
      return;

   const IrtEntry &e = m_irt[irt_id];
   UInt8 elem = e.index_size ? e.index_size : 4;
   UInt32 range = 1;
   if (e.ranged && e.rt_id >= 0 && m_rt[e.rt_id].valid)
      range = std::max<UInt32>(1, m_rt[e.rt_id].predicted);

   for (UInt32 offset = 0; offset + elem <= LINE_SIZE; offset += elem)
   {
      UInt64 index = 0;
      if (!ShadowMemory::getInstance()->lookup(line + offset, elem, index))
      {
         m_indirect_no_value++;
         continue;
      }

      IntPtr target = e.base + ((IntPtr)index << e.shift);
      for (UInt32 r = 0; r < range; r++)
      {
         IntPtr target_line = (target + r * (1 << e.shift)) & ~((IntPtr)LINE_SIZE - 1);
         if (std::find(m_pending_l2.begin(), m_pending_l2.end(), target_line) == m_pending_l2.end())
         {
            m_pending_l2.push_back(target_line);
            m_indirect_issued++;
         }
      }
   }
}

// ---------------------------------------------------------------------------
// Prefetcher interface
// ---------------------------------------------------------------------------

std::vector<IntPtr> DmpPrefetcher::getNextAddress(IntPtr current_address, Core::mem_op_t mem_op_type, IntPtr pc,
                                                  uint64_t uop_idx, core_id_t core_id)
{
   std::vector<IntPtr> prefetches;
   prefetches.swap(m_pending_l1);
   return prefetches;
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

   if (m_debug)
   {
      static UInt32 shown = 0;
      if (shown < 20 && m_accesses > 50000)
      {
         printf("[DMP] access pc=%lx addr=%lx hit=%d op=%d\n", pc, address, (int)hit, (int)mem_op_type);
         fflush(stdout);
         shown++;
      }
      std::pair<UInt64,UInt64> &p = m_pc_profile[pc];
      p.first++;
      if (!hit)
         p.second++;
      if (!m_profile_dumped && m_accesses >= 200000)
      {
         dumpProfile();
         m_profile_dumped = true;
      }
   }

   updateStride(pc, address, m_pending_l1);
   updateRange(pc, address, size ? size : 8);

   for (UInt32 i = 0; i < m_sessions.size(); i++)
   {
      Session &s = m_sessions[i];
      if (s.state == Session::FREE)
         continue;

      // a session that sees nothing useful must not hold its slot forever
      if (++s.observed > m_session_budget)
      {
         m_sessions_abandoned++;
         s.reset();
         continue;
      }

      if (s.state == Session::SELECTING)
         observeForSelection(s, pc, address, hit);
      else if (s.state == Session::COLLECTING)
         observeForCollection(s, pc, address);
   }

   scheduleDetection();

   if (m_debug_next_line && m_pending_l2.size() < 16)
      m_pending_l2.push_back((address & ~((IntPtr)LINE_SIZE - 1)) + LINE_SIZE);
}

void DmpPrefetcher::notifyPrefetchComplete(IntPtr address, SubsecondTime t_done)
{
   m_prefetches_completed++;

   IntPtr line = address & ~((IntPtr)LINE_SIZE - 1);
   for (UInt32 i = 0; i < m_pshr.size(); i++)
   {
      if (!m_pshr[i].valid || m_pshr[i].address != line)
         continue;

      generateIndirect(line, m_pshr[i].irt_id);
      m_pshr[i].valid = false;
   }
}

std::vector<IntPtr> DmpPrefetcher::takePendingPrefetches(SubsecondTime t_now)
{
   std::vector<IntPtr> pending;
   pending.swap(m_pending_l1);
   return pending;
}

std::vector<IntPtr> DmpPrefetcher::takeNextLevelPrefetches(SubsecondTime t_now)
{
   std::vector<IntPtr> pending;
   pending.swap(m_pending_l2);
   return pending;
}

void DmpPrefetcher::dumpProfile()
{

   // the PCs that miss most: the ones candidate selection should be picking
   std::vector<std::pair<UInt64, IntPtr> > by_misses;
   for (std::map<IntPtr, std::pair<UInt64,UInt64> >::const_iterator it = m_pc_profile.begin(); it != m_pc_profile.end(); ++it)
      by_misses.push_back(std::make_pair(it->second.second, it->first));
   std::sort(by_misses.begin(), by_misses.end());

   printf("[DMP] top missing PCs:\n");
   UInt32 shown = 0;
   for (std::vector<std::pair<UInt64, IntPtr> >::const_reverse_iterator it = by_misses.rbegin(); it != by_misses.rend() && shown < 8; ++it, ++shown)
      printf("[DMP]   pc=%lx misses=%" PRId64 " accesses=%" PRId64 "\n",
             it->second, it->first, m_pc_profile[it->second].first);
   fflush(stdout);
}
