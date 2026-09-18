#ifndef __DMP_PREFETCHER_H
#define __DMP_PREFETCHER_H

#include "core.h"
#include "prefetcher.h"

#include <deque>
#include <map>
#include <vector>

// Differential-Matching Prefetcher for indirect memory accesses
// (G. Fu et al., "Differential-Matching Prefetcher for Indirect Memory Access",
// HPCA 2024).
//
// Sits at the L1 D-cache. A built-in stride prefetcher brings in the index
// stream (a[i]) and feeds candidate index PCs to the Index Queue. For an index
// PC, the Indirect Candidate Scoreboard picks the PC that misses most often
// right after it; the Index Table then collects the differences between the
// values that index PC loads, and the Target Table the differences between the
// candidate's addresses. Matching the two sequences (target differences shifted
// right by 0-3 bits) identifies an indirection pair and yields its element size
// and base address, which are kept in the Indirect Relation Table.
//
// Prefetching runs one step ahead of the program: when a prefetched index line
// arrives, its elements are read and turned into target addresses
// base + (index << shift), issued into the L2 so they do not evict L1 lines.
// A detected target PC re-enters the Index Queue, which is how multi-level
// patterns (y[x[a[i]]]) are found.
//
// Values of loaded data come from ShadowMemory, which recovers memory contents
// from the values recorded in the SIFT trace.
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
      virtual std::vector<IntPtr> takeNextLevelPrefetches(SubsecondTime t_now);

   private:
      static const UInt32 LINE_SIZE = 64;
      static const UInt32 RANGE_BUCKETS = 11;   // 1-2, 3-4, ... 19-20, >20

      // --- built-in stride prefetcher (brings in the index stream) ---
      struct StrideEntry
      {
         IntPtr pc;
         IntPtr last_address;
         IntPtr last_prefetched_line;   // avoid re-issuing for every element of a line
         SInt64 stride;
         UInt32 confidence;
         bool valid;
         StrideEntry() : pc(0), last_address(0), last_prefetched_line(0), stride(0), confidence(0), valid(false) {}
      };

      // --- Index Queue: PCs that may produce indices ---
      struct IqEntry
      {
         IntPtr pc;
         UInt32 tried;
         UInt32 matched;
         bool valid;
         IqEntry() : pc(0), tried(0), matched(0), valid(false) {}
      };

      // --- one detection session (ICS + IT + TT of the paper) ---
      struct Session
      {
         enum State { FREE, SELECTING, COLLECTING };
         State state;
         IntPtr index_pc;
         IntPtr target_pc;

         // Indirect Candidate Scoreboard
         struct Candidate { IntPtr pc; UInt32 misses; };
         std::vector<Candidate> candidates;
         UInt32 window_misses;
         bool window_open;

         // Index Table
         UInt64 last_index_value;
         bool have_index_value;
         UInt8 index_size;
         std::deque<SInt64> index_diffs;
         IntPtr last_index_line;        // vector loads are seen once per line
         bool have_index_line;

         // Target Table
         IntPtr last_target_address;     // last address kept (range filtered)
         IntPtr last_raw_address;        // last address seen, for the range filter
         UInt8 last_target_size;
         bool have_target_address;
         std::deque<SInt64> target_diffs;
         UInt32 current_range;
         UInt32 max_range;

         // A detection attempt is given a bounded budget: the paper retries
         // detection for an index PC rather than watching one pair forever.
         UInt32 attempts;
         UInt64 observed;

         Session() { reset(); }
         void reset();
      };

      // --- Indirect Relation Table: the detected pairs ---
      struct IrtEntry
      {
         IntPtr index_pc;
         IntPtr target_pc;
         IntPtr base;
         UInt8 shift;
         UInt8 index_size;
         bool ranged;
         SInt32 rt_id;
         bool valid;
         IrtEntry() : index_pc(0), target_pc(0), base(0), shift(0), index_size(0), ranged(false), rt_id(-1), valid(false) {}
      };

      // --- Range Table: how many consecutive elements a target PC reads ---
      struct RtEntry
      {
         IntPtr target_pc;
         UInt32 histogram[RANGE_BUCKETS];
         UInt32 predicted;
         UInt32 current_range;
         IntPtr last_address;
         UInt8 element_size;
         bool valid;
         RtEntry() { clear(); }
         void clear();
      };

      // --- Prefetch Status Handling Register: index prefetches in flight ---
      struct PshrEntry
      {
         IntPtr address;      // line that was prefetched
         SInt32 irt_id;       // pair whose index stream it belongs to
         bool valid;
         PshrEntry() : address(0), irt_id(-1), valid(false) {}
      };

      // detection
      void updateStride(IntPtr pc, IntPtr address, std::vector<IntPtr> &prefetches);
      void addIndexPc(IntPtr pc);
      void scheduleDetection();
      void observeForSelection(Session &s, IntPtr pc, IntPtr address, bool hit);
      void observeForCollection(Session &s, IntPtr pc, IntPtr address);
      bool differentialMatch(Session &s);
      SInt32 allocateIrt(const IrtEntry &entry);
      SInt32 allocateRt(IntPtr target_pc, UInt8 element_size, UInt32 first_range);
      void updateRange(IntPtr pc, IntPtr address, UInt8 size);

      // prefetch generation
      void recordIndexPrefetch(IntPtr address, SInt32 irt_id);
      void generateIndirect(IntPtr line, SInt32 irt_id);

      const core_id_t m_core_id;
      const String m_config_name;

      // sizes (defaults are the paper's)
      const UInt32 m_sample_window;
      const UInt32 m_ics_candidates;
      const UInt32 m_num_sessions;
      const UInt32 m_iq_entries;
      const UInt32 m_irt_entries;
      const UInt32 m_rt_entries;
      const UInt32 m_pshr_entries;
      const UInt32 m_index_diff_len;
      const UInt32 m_target_diff_len;
      const UInt32 m_stride_entries;
      const UInt32 m_stride_degree;
      const UInt32 m_stride_confidence;
      const UInt32 m_max_attempts;
      const UInt64 m_session_budget;
      const bool m_debug_next_line;
      const bool m_debug;
      const UInt64 m_debug_pc;
      bool m_dbg_seen_stride = false;
      UInt32 m_dbg_match_prints = 0;

      std::vector<StrideEntry> m_stride;
      std::vector<IqEntry> m_iq;
      std::vector<Session> m_sessions;
      std::vector<IrtEntry> m_irt;
      std::vector<RtEntry> m_rt;
      std::vector<PshrEntry> m_pshr;

      std::vector<IntPtr> m_pending_l1;
      std::vector<IntPtr> m_pending_l2;

      // statistics
      UInt64 m_accesses;
      UInt64 m_loads;
      UInt64 m_value_known;
      UInt64 m_value_unknown;
      UInt64 m_prefetches_completed;
      UInt64 m_detections_started;
      UInt64 m_pairs_detected;
      UInt64 m_pairs_single;
      UInt64 m_pairs_ranged;
      UInt64 m_indirect_issued;
      UInt64 m_indirect_no_value;
      UInt64 m_stride_issued;
      UInt64 m_targets_selected;
      UInt64 m_match_attempts;
      UInt64 m_sessions_abandoned;
      bool m_profile_dumped;

      // debug only: misses and accesses per PC, dumped at the end
      std::map<IntPtr, std::pair<UInt64,UInt64> > m_pc_profile;

      void dumpProfile();
};

#endif // __DMP_PREFETCHER_H
