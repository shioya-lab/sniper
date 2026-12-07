/*
 * This file is covered under the Interval Academic License, see LICENCE.academic
 */

#ifndef ROBTIMER_HPP_
#define ROBTIMER_HPP_

#include "interval_timer.h"
#include "rob_contention.h"
#include "stats.h"
#include "hooks_manager.h"
#include "magic_server.h"
#include "vector_dependencies.h"
#include "register_manager.hpp"
#include "mem_stats_manager.h"
#include "priority_manager.hpp"
#include "rob_timer_vector_trace.h"

#include <deque>
#include <list>
#include <set>
#include <map>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <string>

// Maximum size for vector register history
#define MAX_VECTOR_REG_HISTORY_SIZE 32

#define ROB_DEBUG_PRINTF(...) { if (enable_rob_debug_seqnumber || (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle)) { fprintf(stderr, __VA_ARGS__); }}
#define KANATA_PRINTF(...) { if (m_active_kanata_gen && m_konata_count < m_konata_count_max) { fprintf(m_core->getKanataFp(), __VA_ARGS__); }}
#define RESERVE_DEBUG_PRINTF(...) { if (enable_reserve_log) { fprintf(stderr, __VA_ARGS__); }}

class RobTimer
{
private:
   class RobEntry
   {
      private:
         static const size_t MAX_INLINE_DEPENDANTS = 8;
         size_t numInlineDependants;
         RobEntry* inlineDependants[MAX_INLINE_DEPENDANTS];
         std::vector<RobEntry*> *vectorDependants;
         std::vector<uint64_t> addressProducers;
         UInt64 commitDependant; // SequenceNumber

      public:
         void init(DynamicMicroOp *uop, UInt64 sequenceNumber);
         void free();

         void addDependant(RobEntry* dep);
         uint64_t getNumDependants() const;
         RobEntry* getDependant(size_t idx) const;

         void addAddressProducer(UInt64 sequenceNumber) { addressProducers.push_back(sequenceNumber); }
         UInt64 getNumAddressProducers() const { return addressProducers.size(); }
         UInt64 getAddressProducer(size_t idx) const { return addressProducers.at(idx); }

         void setCommitDependant(UInt64 sequenceNumber) { commitDependant = sequenceNumber; }
         UInt64 getCommitDependant() { return commitDependant; }

         DynamicMicroOp *uop;
         SubsecondTime fetch;
         SubsecondTime dispatched;
         SubsecondTime ready;    // Once all dependencies are resolved, cycle number that this uop becomes ready for issue
         SubsecondTime readyMax; // While some but not all dependencies are resolved, keep the time of the latest known resolving dependency
         // [DISAMBIG-HAZARD] split readyMax so loads can later compare "ready
         // time from register deps" vs "ready time from memory deps". When the
         // memory side is the strictly later one, the load would have caused
         // a memory-disambiguation flush had we let it speculate.
         SubsecondTime regReadyMax;
         SubsecondTime memReadyMax;
         // PC + addr of the *latest* (memReadyMax-producing) store dep so the
         // hazard CSV can pair load-PC with the actual conflicting store-PC.
         uint64_t lastMemDepStorePc;
         uint64_t lastMemDepAddr;
         SubsecondTime addressReady;
         SubsecondTime addressReadyMax;
         SubsecondTime issued;
         SubsecondTime done;
         UInt64        lpiq_inserted;
         UInt64        lpiq_released;

         uint64_t global_sequence_id;

         bool kanata_registered;  // Indicate Kanata Format Instruction Registered
         size_t phy_reg_index;    // Physical Register allocated index

         bool front_stall_now;

         bool lost_ooo_counted;  // (2026-07-11) lost-OoO(ready だが in-order 制約で潰された)を命令単位で1回だけ数えるためのフラグ
         bool war_renamed;       // (2026-11-01 #96 案b) WAR 回避のため、ordered set だが新しい物理レジスタを確保した (全 uop に継承)
         int8_t vinf_cls;        // (2026-10-31 #96) 先頭 uop のみ: k*3+s (k=ld/st/ar, s=reo/ord/nod)。-1 = 対象外 (スカラ・vset・後続 uop)
         bool vreg_alloc_done;   // (2026-11-14) vec_alloc_at_issue: このグループ(first uop に記録)が物理レジスタを確保済みか
         bool tainted;           // (2026-07-12) default_inorder 用: この命令が「ミス本人 or ミスの子孫」か。dispatch で決定、in-flight tainted count に加算。
   };

   const uint64_t dispatchWidth;
   const uint64_t commitWidth;
   const uint64_t windowSize;
   const uint64_t robHwSize;
   const uint64_t rsEntries;
   const uint64_t misprediction_penalty;
   const bool m_store_to_load_forwarding;
   const bool m_no_address_disambiguation;
   const bool inorder;
   const bool vector_inorder;
   const bool lsu_inorder;
   const bool v_to_s_fence;
   const bool m_gather_scatter_merge;
   const bool m_vec_preload;
   uint64_t m_vsetvl_producer = INVALID_SEQNR;
   uint64_t m_konata_count_max;
   uint64_t m_konata_count = 0;

   Core *m_core;

   typedef CircularQueue<RobEntry> Rob;
   Rob rob;
   uint64_t m_num_in_rob;
   uint64_t m_rs_entries_used;
   RobContention *m_rob_contention;
   uint64_t m_num_in_rob_head;

   bool m_roi_started; // due to record roi_start time
   bool m_enable_o3;
   bool m_enable_kanata;
   bool m_active_o3_gen;
   bool m_active_kanata_gen;
   SubsecondTime m_last_kanata_time;
   bool m_kanata_generated_in_this_region;
   bool m_get_konata_whole; // ROIとは関係なく、すべての実行領域をKonataでトレースする

   // When getMemAccessMerge=true, use this value
   uint64_t m_previous_latency;
   HitWhere::where_t m_previous_hit_where;

   ComponentTime now;
   SubsecondTime frontend_stalled_until;
   bool in_icache_miss;
   SubsecondTime last_store_done;
   ContentionModel load_queue;
   ContentionModel store_queue;
   UInt64 vec_load_queue;
   UInt64 vec_store_queue;
   UInt64 vec_store_queue_max;
   UInt64 scalar_load_queue;
   UInt64 scalar_store_queue;
   bool m_cfg_bloom_filter;
   bool m_cfg_vldq_assign_inorder;  // true: in-order(予約グループ)vec load にも VLDQ を割り当てる(スキップ無効化)
   UInt64 m_vlen;

   uint64_t nextSequenceNumber;
   bool will_skip;
   SubsecondTime time_skipped;

   bool enable_rob_timer_log;
   bool enable_reserve_log;
   UInt64 rob_start_cycle;
   UInt64 rob_debug_seqnumber;
   bool enable_rob_debug_seqnumber = false;
   bool enable_gatherscatter_log;
   bool m_gs_collecting = false;
   UInt64 m_gs_pc = 0;
   UInt64 m_gs_seq = 0;
   std::string m_gs_type;
   std::vector<UInt64> m_gs_addresses;

   RegisterDependencies* const registerDependencies;
   MemoryDependencies* const memoryDependencies;
   VectorDependencies* const vectorDependencies;

   int addressMask;

   UInt64 m_uop_type_count[MicroOp::UOP_SUBTYPE_SIZE];
   UInt64 m_uops_total;
   UInt64 m_uops_x87;
   UInt64 m_uops_pause;

   UInt64 m_inst_type_count[MicroOp::UOP_SUBTYPE_SIZE];
   UInt64 m_inst_total;

   uint64_t m_numICacheOverlapped;
   uint64_t m_numBPredOverlapped;
   uint64_t m_numDCacheOverlapped;

   uint64_t m_numLongLatencyLoads;
   uint64_t m_numTotalLongLatencyLoadLatency;

   uint64_t m_numSerializationInsns;
   uint64_t m_totalSerializationLatency;

   uint64_t m_totalHiddenDCacheLatency;
   uint64_t m_totalHiddenLongerDCacheLatency;
   uint64_t m_numHiddenLongerDCacheLatency;

   SubsecondTime m_outstandingLongLatencyInsns;
   SubsecondTime m_outstandingLongLatencyCycles;
   SubsecondTime m_lastAccountedMemoryCycle;

   uint64_t m_loads_count;
   SubsecondTime m_loads_latency;
   uint64_t m_stores_count;
   SubsecondTime m_stores_latency;

   // [DISAMBIG-HAZARD] counts loads whose memory dep was strictly the last
   // dep to resolve. Such loads would have been flushed in a real OoO core
   // that speculates load issue without knowing the conflicting store addr.
   uint64_t m_mem_disambig_hazard_count;
   uint64_t m_mem_disambig_hazard_vec_count;
   SubsecondTime m_mem_disambig_hazard_cycles_gain;

   // [DISAMBIG-HAZARD] (load_pc, store_pc) -> { count, total cycles gained,
   // sample conflicting addr, is_vec load? }. Dumped to mem_disambig_hazard.csv
   // at simulation end.
   struct DisambigHazardEntry {
      uint64_t count;
      SubsecondTime cycles_gain;
      uint64_t sample_addr;
      bool is_vector;
   };
   std::map<std::pair<uint64_t, uint64_t>, DisambigHazardEntry> m_disambig_hazard_map;

   uint64_t m_VtoS_RdRequests;
   uint64_t m_VtoS_WrRequests;

   uint64_t m_alu_num_in_rs;
   uint64_t m_lsu_num_in_rs;
   uint64_t m_fpu_num_in_rs;
   uint64_t m_vec_num_in_rs;

   uint64_t m_alu_window_size;
   uint64_t m_lsu_window_size;
   uint64_t m_fpu_window_size;
   uint64_t m_vec_window_size;

   uint64_t vec_ooo_issue_count;
   uint64_t scalar_ooo_issue_count;

   uint64_t m_inst_vec_reserve_count;

   uint64_t vector_overtake_vector_issue_count;
   uint64_t vector_overtake_scalar_issue_count;
   uint64_t scalar_overtake_vector_issue_count;
   uint64_t scalar_overtake_scalar_issue_count;

   bool m_enable_ooo_check;
   uint64_t m_ooo_check_region;
   uint64_t m_ooo_region_count;

   SubsecondTime m_latest_vecmem_commit_time;

   uint64_t m_totalProducerInsDistance;
   uint64_t m_totalConsumers;
   std::vector<uint64_t> m_producerInsDistance;

   PerformanceModel *perf;

#if DEBUG_IT_INSN_PRINT
   FILE *m_insn_log;
#endif

   uint64_t m_numMfenceInsns;
   uint64_t m_totalMfenceLatency;

   // CPI stacks
   SubsecondTime m_cpiBase;
   SubsecondTime m_cpiBranchPredictor;
   SubsecondTime m_cpiSerialization;
   SubsecondTime m_cpiALURSFull;
   SubsecondTime m_cpiFPURSFull;
   SubsecondTime m_cpiLSURSFull;
   SubsecondTime m_cpiVECRSFull;
   SubsecondTime m_cpiSPhyRegFull;
   SubsecondTime m_cpiVPhyRegFull;

   UInt64 m_statsALURSMax;
   UInt64 m_statsFPURSMax;
   UInt64 m_statsLSURSMax;
   UInt64 m_statsVECRSMax;

   SubsecondTime m_cpiLDQFull;
   SubsecondTime m_cpiSTQFull;
   SubsecondTime m_cpiVLDQFull;
   SubsecondTime m_cpiVSTQFull;

   UInt64 m_intRegisterFull;
   UInt64 m_floatRegisterFull;
   UInt64 m_vectorRegisterFull;

   typedef enum {
      None,
      ALURsFull,
      FPURsFull,
      LSURsFull,
      VECRsFull,
      LDQFull,
      STQFull,
      VLDQFull,
      VSTQFull,
      IPhyRegFull,
      FPhyRegFull,
      VPhyRegFull,
      RobFull,
      RobFullHead,
      FrontStall_Max
   } frontstall_t;

   String FrontStallString (frontstall_t idx) {
      switch(idx)
      {
         case frontstall_t::None:          return "None";
         case frontstall_t::ALURsFull:     return "ALURsFull";
         case frontstall_t::FPURsFull:     return "FPURsFull";
         case frontstall_t::LSURsFull:     return "LSURsFull";
         case frontstall_t::VECRsFull:     return "VECRsFull";
         case frontstall_t::LDQFull:       return "LDQFull";
         case frontstall_t::STQFull:       return "STQFull";
         case frontstall_t::VLDQFull:      return "VLDQFull";
         case frontstall_t::VSTQFull:      return "VSTQFull";
         case frontstall_t::IPhyRegFull:   return "IntPhyRegFull";
         case frontstall_t::FPhyRegFull:   return "FloatPhyRegFull";
         case frontstall_t::VPhyRegFull:   return "VecPhyRegFull";
         case frontstall_t::RobFull:       return "RobFull";
         case frontstall_t::RobFullHead:   return "RobFullHead";
         case frontstall_t::FrontStall_Max:return "FrontStall_Ma";
         default                        : return "?????";
      }
   }
   frontstall_t m_frontstall_idx;
   SubsecondTime m_frontstall[FrontStall_Max];

   std::vector<SubsecondTime> m_cpiInstructionCache;
   std::vector<SubsecondTime> m_cpiDataCache;

   SubsecondTime *m_cpiCurrentFrontEndStall;

   const bool m_mlp_histogram;
   static const unsigned int MAX_OUTSTANDING = 32;
   std::vector<std::vector<SubsecondTime> > m_outstandingLoads;
   std::vector<SubsecondTime> m_outstandingLoadsAll;

   std::vector<UInt64> m_bank_info;

   RobEntry *findEntryBySequenceNumber(UInt64 sequenceNumber);
   SubsecondTime* findCpiComponent();
   void countOutstandingMemop(SubsecondTime time);
   void printRob(bool is_output=true, bool enable_check=true);

   void execute(uint64_t& instructionsExecuted, SubsecondTime& latency);
   SubsecondTime doDispatch(SubsecondTime **cpiComponent);
   bool checkFrontendStall(RobEntry *entry, SubsecondTime **cpiFrontEnd);  // true: stall, false: not stall
   bool allocateRegister (RobEntry *entry, SubsecondTime **cpiFrontEnd);
   void releaseRegister (RobEntry *entry);
   SubsecondTime doIssue();
   SubsecondTime doCommit(uint64_t& instructionsExecuted);

   void issueInstruction(uint64_t idx, SubsecondTime &next_event);

   // Physical Register: Freelist
   vec_reserve_policy_t m_vec_reserve_policy;

   std::list<UInt64> m_lpiq_fifo;
   UInt64 m_lpiq_inserted;   // LPIQに挿入された回数
   UInt64 m_lpiq_overflow;   // LPIQがオーバーフローした回数

   bool   m_lowpri_inst_find_mode;       // 最長レイテンシの命令に依存する命令を探すモード
   UInt64 m_lowpri_inst_find_mode_start; // 探せないときのタイムアウトに使うカウンタ
   UInt64 m_long_latency_pc;             // 最長レイテンシのPC

   // 統計情報 : W-FIFOにどれくらいどの命令が入ったか
   std::unordered_map<UInt64, std::pair<UInt64, String>> m_lpiq_stats;  // first: PC, second: <Count, assembly>
   inline void UpdateLPIQStats(DynamicMicroOp *uop) {
      // Update stats
      auto lpiq_it = m_lpiq_stats.find(uop->getMicroOp()->getInstruction()->getAddress());
      if (lpiq_it == m_lpiq_stats.end()) {
         m_lpiq_stats.insert(std::make_pair(uop->getMicroOp()->getInstruction()->getAddress(),
                                             std::make_pair(1, uop->getMicroOp()->getInstruction()->getDisassembly()))); // Not found
      } else {
         (lpiq_it->second).first++; // Found
      }
   }

   // この vec load が「in-order に発行される」と判定済みかどうか。
   // VLDQ は基本的に「OoO に発行された vec load が、未完了の若い store と
   // address overlap していないかを後追いで検証するため」のキュー。
   // 発行が in-order に強制される load では disambig 対象が原理的に
   // 存在しないので、VLDQ slot を割く意味が無い。
   // 判定は doIssue (line 2089 付近) の dyn_vector_inorder と同条件:
   //   - 全 vec が in-order (vector_inorder)
   //   - vec mem が in-order (lsu_inorder)
   //   - reserve policy 系 + 予約レジスタグループ所属 (RFLOW 等で頻出)
   inline bool is_dyn_inorder_vecload (DynamicMicroOp *uop) {
      if (!uop->getMicroOp()->isVecLoad()) return false;
      if (vector_inorder) return true;
      if (lsu_inorder)    return true;
      if ((m_vec_reserve_policy == vec_reserve_policy_t::VecReserveParOOO ||
           m_vec_reserve_policy == vec_reserve_policy_t::VecReserveNWindow ||
           m_vec_reserve_policy == vec_reserve_policy_t::VecReserveFlow   ||
           m_vec_reserve_policy == vec_reserve_policy_t::VecReserveStatic) &&
          !uop->getVecNormalAtAlloc()) {
         // [VLDQ-deadlock fix 2026-07-08] live な isUseReserveRegisterGroup() は多uop 命令の
         // first/last で食い違い、is_vldq_assign(first uop)と is_vldq_release(last uop)が
         // 非対称になって VLDQ がリーク→枯渇→dispatch デッドロック(pr_road 等 graph)。
         // register-fix で全 uop へ記録した first uop の確保決定(getVecNormalAtAlloc)で
         // 判定し first/last を一致させる(in-order = 実レジスタ未確保 = !normal)。
         return true;
      }
      return false;
   }

   inline bool is_vldq_assign (DynamicMicroOp *uop) {
      if (!uop->getMicroOp()->isVecLoad()) {
         return false;
      }
      // [VLDQ-INORDER-SKIP] in-order と判定された vec load は VLDQ を取らない。
      // vldq_assign_inorder=true なら skip を無効化し in-order load にも VLDQ を割り当てる(比較用)。
      if (!m_cfg_vldq_assign_inorder && is_dyn_inorder_vecload(uop)) {
         return false;
      }
      if (m_cfg_bloom_filter) {
         // Bloom Filter
         return uop->isFirst();
      } else {
         return true;
      }
   }

   inline bool is_vldq_release (DynamicMicroOp *uop) {
      if (!uop->getMicroOp()->isVecLoad()) {
         return false;
      }
      // assign で取らなかった load は release もしない (対称性)。
      if (!m_cfg_vldq_assign_inorder && is_dyn_inorder_vecload(uop)) {
         return false;
      }
      if (m_cfg_bloom_filter) {
         // Bloom Filter
         return uop->isLast();
      } else {
         return true;
      }
   }

   // inline bool IsInLPIQ (DynamicMicroOp *uop) {
   //    for (auto id: m_lpiq_fifo) {
   //       if (id == uop->getSequenceNumber()) {
   //          return true;
   //       }
   //    }
   //    return false;
   // }

   // 統計情報 : ベクトルメモリアクセスのキャッシュ・ヒット・ミス頻度
   class dcache_stats_t {
     public:
      UInt64 hitwhere[HitWhere::NUM_HITWHERES];
      String assembly;
      dcache_stats_t() {
         for (int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++) {
            hitwhere[h] = 0;
         }
      }
   } ;
   std::unordered_map<UInt64, dcache_stats_t*> m_vec_dcache_stats;  // <PC, <<Hit, Miss>, assembly>>
   inline void UpdateVecDCacheStats(DynamicMicroOp *uop, int hitwhere) {
      // Update stats
      auto vec_dcache_it = m_vec_dcache_stats.find(uop->getMicroOp()->getInstruction()->getAddress());
      if (vec_dcache_it == m_vec_dcache_stats.end()) {
         dcache_stats_t *s = new dcache_stats_t();
         s->hitwhere[hitwhere] = 1;
         s->assembly = uop->getMicroOp()->getInstruction()->getDisassembly();
         m_vec_dcache_stats.insert(std::make_pair(uop->getMicroOp()->getInstruction()->getAddress(), s)); // Not found
      } else {
         // Found
         (vec_dcache_it->second)->hitwhere[hitwhere]++;
      }
   }

   size_t m_num_vecload = 0;
   size_t m_num_vecload_hit = 0;
   size_t m_num_vecload_reserve = 0;  // 計装(2026-06-17): in-order(Reserve)に倒されたベクトルロード数。Normal=num_vecload-reserve
   size_t m_num_vecload_reserve_hit = 0;  // 計装(2026-07-05): reserve(in-order)判定 かつ L1D ヒットのロード数。
                                          // これ1個で判定×実際の混同行列が完成する:
                                          //   FalseInOrder = reserve - reserve_hit (in-order にしたが実ミス)
                                          //   FalseOoO     = l1d_hit - reserve_hit (OoO にしたが実ヒット)
   size_t m_num_vldq_alloc = 0;  // 計装(2026-07-08): VLDQ(vec_load_queue)を実際に割り当てた回数。
   // (2026-10-30 #95) VLDQ の利用内訳とマージ機会 (Bloom VLDQ 時のみ, タイミング非影響)
   //   vl_insn: ディスパッチしたベクトルロード命令 / vl_ordered: うち ordered set (VLDQ を取らない)
   //   alloc_{unit,strided,indexed,other}: 確保したエントリの種別 (unit = cache-line squash 対象 = unit-stride/whole-reg/stride0)
   //   pair_*: 確保のたびに直前の確保ロードと比べる。live = 直前のロードがまだ VLDQ にいる,
   //           store = 間にストア(スカラ/ベクトル)がディスパッチされた, unit_adj = 両方 unit で直前の末尾 == 今回の先頭
   //   occ_sum/occ_max: 確保時点の使用中エントリ数 (今回分を含む) の合計と最大
   UInt64 m_vldq_vl_insn = 0, m_vldq_vl_ordered = 0;
   // (2026-10-31 #96) 動的ベクトル命令の分類 (タイミング非影響)。dispatch 時の first uop で 1 命令 1 回数える。
   //   [種別 0=load 1=store 2=その他(演算等)][0=reordered set(実レジスタ確保) 1=ordered set(予約群) 2=ベクトルの宛先なし]
   UInt64 m_vcls[3][3] = {{0}};
   UInt64 m_vcls_vset = 0;   // vsetvl/vsetvli/vsetivli (分類から除外)
   void vclsDispatch(RobEntry *entry);
   // (2026-10-31 #96 Q13/Q2) 追い越しと同時存在数の計装 (タイミング非影響)。
   //   vovt_iss: 先頭 uop の発行数, vovt_v: より古い未発行のベクトル uop がある状態で発行, vovt_any: スカラ含む
   UInt64 m_vovt_iss[3][3] = {{0}}, m_vovt_v[3][3] = {{0}}, m_vovt_any[3][3] = {{0}};
   //   in-flight (先頭 uop の dispatch〜commit) 命令数。[0]=reordered, [1]=ordered(ベクトル宛先), [2]=全ベクトル命令
   UInt64 m_vinf_cur[3] = {0}, m_vinf_sum[3] = {0}, m_vinf_max[3] = {0};
   UInt64 m_vinf_hist[17] = {0};   // reordered の in-flight 数を 8 刻みで区切ったサイクル数 (最後は 128 以上)
   UInt64 m_vinf_last_cyc = 0, m_vinf_cycles = 0;
   void vinfTick();
   // (2026-11-01 #96) ordered set の追い越しの安全性。
   //   m_cfg_ordered_strict: 0=従来 (より古い ordered set の未発行だけで止める), 1=より古い未発行のベクトル uop があれば
   //   ordered set とベクトルストアを発行しない, 2=1 に加えてより古い未発行のスカラ uop でも止める。
   int m_cfg_ordered_strict = 0;
   bool m_cfg_ordered_war_rename = false;   // (2026-11-01 #96 案b) dispatch 時に WAR があれば ordered set 命令にも物理レジスタを確保し、strict の対象から外す
   UInt64 m_war_rename_count = 0;           // 案b で物理レジスタを追加確保した ordered set 命令数
   bool hasOlderUnissuedReader(dl::Decoder::decoder_reg r);
   //   ordered set (ベクトル宛先あり [0] / ベクトルストア [1]) の先頭 uop の発行時の状況。
   //   iss: 発行数, v: より古い未発行のベクトル uop あり, any: スカラ含む, vld: より古い未発行のベクトルロードあり,
   //   war: より古い未発行の uop が、この命令の宛先ベクトルレジスタを読む (in-place 上書きの WAR)
   UInt64 m_oovt_iss[2] = {0}, m_oovt_v[2] = {0}, m_oovt_any[2] = {0}, m_oovt_vld[2] = {0}, m_oovt_war = 0;
   UInt64 m_vldq_alloc_unit = 0, m_vldq_alloc_strided = 0, m_vldq_alloc_indexed = 0, m_vldq_alloc_other = 0;
   UInt64 m_vldq_pair_live_nostore = 0, m_vldq_pair_live_store = 0, m_vldq_pair_dead = 0;
   UInt64 m_vldq_pair_unit_adj = 0, m_vldq_pair_unit_adj_nostore = 0;
   UInt64 m_vldq_occ_sum = 0, m_vldq_occ_max = 0;
   UInt64 m_vldq_capacity = 0;
   uint64_t m_vldq_last_inst = UINT64_MAX;   // 直前に VLDQ を確保したロード命令の命令 seq
   bool     m_vldq_last_live = false, m_vldq_last_unit = false;
   uint64_t m_vldq_last_end = 0;              // そのロードの最終アクセス末尾 (排他)
   UInt64   m_vldq_stores_since = 0;          // 直前の確保以降にディスパッチされたストア命令数
   uint64_t m_vldq_last_store_inst = UINT64_MAX;
   void vldqStatsDispatch(DynamicMicroOp &uop, bool assigned);
   void vldqStatsRelease(DynamicMicroOp *uop);
   // (2026-07-20) VLDQ リーク検出。is_vldq_assign(first uop)と is_vldq_release(last uop)が
   //   非対称になると VLDQ が枯渇して dispatch デッドロックする(既知: pr_road 等)。selective-inorder の
   //   taint 判定は全 uop で評価されるため、命令途中でカウンタが閾値を跨ぐと判定がブレうる。
   //   alloc == release なら リーク無し。ROI 終了時に差があればリーク。
   // (2026-07-20) VLDQ リーク犯人特定用: PC 別に assign/release 回数を数え、差が出た PC を dump する。
                                 // dispatch で is_vldq_assign() が真になった uop 数 = --vec_load_queue のイベント数。
                                 // base(bloom=false=要素単位: 各uop)/rflow(bloom=true=命令単位: firstのみ)/
                                 // in-order(is_dyn_inorder_vecload で assign スキップ=非計上)を正しく反映。
                                 // McPAT の VLDQ 動的電力(v_ooo LoadQ の load_instructions)の正確な入力。
   inline void UpdateVecLoadHit (bool is_cache_hit, bool is_reserve) {
      m_num_vecload++;
      m_num_vecload_hit = m_num_vecload_hit + is_cache_hit;
      m_num_vecload_reserve += is_reserve;
      m_num_vecload_reserve_hit += (is_cache_hit && is_reserve);
   }
   // 計装(2026-07-05): 全ベクトル命令の in-order(Reserve) 分類比率用。retire ループ(isFirst)で
   // 命令単位に計数するので inst-vec-reserve-count(uop/replay で過大計上)より信頼できる。
   size_t m_num_vecinst = 0;
   size_t m_num_vecinst_reserve = 0;

   // 統計情報 : プリロードがどれくらい発行されたか
   std::unordered_map<UInt64, std::pair<UInt64, String>> m_preload_stats;  // first: PC, second: <Count, assembly>
   inline void UpdatePreloadStats(DynamicMicroOp *uop) {
      // Update stats
      auto preload_it = m_preload_stats.find(uop->getMicroOp()->getInstruction()->getAddress());
      if (preload_it == m_preload_stats.end()) {
         m_preload_stats.insert(std::make_pair(uop->getMicroOp()->getInstruction()->getAddress(),
                                               std::make_pair(1, uop->getMicroOp()->getInstruction()->getDisassembly()))); // Not found
      } else {
         (preload_it->second).first++; // Found
      }
   }


   void setVSETDependencies(DynamicMicroOp& microOp, uint64_t lowestValidSequenceNumber);

   bool UpdateNormalBindPhyRegAllocation(uint64_t rob_idx);

   bool m_1st_issue_in_cycle;

   UInt64 m_last_lpiq_sequencenumber;
   bool InsertLPIQ (DynamicMicroOp *uop, DynamicMicroOp::lpiq_t reason);
   bool InsertResRegLPIQ (DynamicMicroOp *uop) {
      return InsertLPIQ (uop, DynamicMicroOp::lpiq_t::RESREG);
   }
   bool InsertTransRegLPIQ (DynamicMicroOp *uop) {
      return InsertLPIQ (uop, DynamicMicroOp::lpiq_t::TRANSREG);
   }
   bool AllocNonpriVecRegisters (uint64_t rob_idx, DynamicMicroOp *uop, dl::Decoder::decoder_reg dest_reg);
   bool UpdateReservedBindPhyRegAllocation(uint64_t rob_idx);
   bool UpdateLateBindPhyRegAllocation(uint64_t rob_idx);
   void preloadInstruction (uint64_t idx);

   RegisterManager *m_reg_manager;

   bool ReserveVSTQ (uint64_t rob_idx);
   void releaseLPIQ ();

   bool UpdateArchRegWAW(uint64_t rob_idx);

   uint64_t m_late_bind_flush_count;
   uint64_t m_full_dispatch_stall_count;

   uint64_t m_preload_count;

   ComponentTime m_last_committed_time;
   UInt64 m_committed_instructions = 0;
   UInt64 m_stop_icount = 0;

   const String m_app;
   const UInt64 m_pref_target_log;

   const bool m_vec_store_inorder;
   const bool m_cfg_default_inorder;  // (2026-07-12) 新機構: 既定 in-order、ミス在flight中のみ独立命令を OoO(MLP-aware)。既定 false=現行(既定 OoO)。
   const std::unordered_set<UInt64> m_dino_ooo_exempt_pcs;  // (2026-07-23) 上界測定: この PC は常時 OoO(in-order 化免除)。
   int m_inflight_tainted_count;          // (2026-07-12) in-flight の「ミス本人 or 子孫」命令数。dispatch で tainted を +1、commit で -1。>0 なら「ミスが宙に浮いている」。
   const int  m_portbusy_occ;   // 1 uop の vec-mem ポート占有cyc = min(vlen/dlen, cacheline*8/dlen)
   // (2026-07-19) selective-inorder 機構(利用率版の精密化): 「ポートの連続空き(前回 vec-mem 発行からの gap)が
   //   idle 閾値超」かつ「その vec load が ready なのに InO 制約で blocked 閾値以上発行できなかった(now-ready)」
   //   を満たす load PC を学習し OoO 化。ready-blocked 条件で、axpy の「自分が TLB walk 中でポートが空く
   //   (=埋める ready な独立ロード無し=ready 遅い)」ケースを除外する。PC 別 +1/−1。
   const int  m_dino_idle_thresh;           // ポート idle gap 閾値(cyc)。既定 6
   const int  m_dino_blocked_thresh;        // ready-but-InO-blocked 継続閾値(cyc)。既定 6
   const int  m_dino_add_thresh;            // カウンタがこの値以上で taint。既定 2
   const int  m_dino_counter_max;           // 飽和上限。既定 7
   // (2026-07-20) selective-inorder の PC 表を有限ハードウェア構造としてモデル化する。
   //   従来は無制限 unordered_map = 「PC 毎に専用カウンタを無限個持てる」実装不可能な前提だった。
   //   ReserveFlow の trigger table(既定8エントリ+FIFO evict)と同格に揃えないと比較が不公平。
   //   config selective-inorder_table_size: 既定 8。**0 を指定すると無制限**(従来動作=性能の上界測定用)。
   //   置換は ReserveFlow 同様 FIFO(pop_front)。evict されたエントリの学習値は失われる。
   struct dino_entry_t {
      UInt64 pc;
      int    counter;   // 飽和カウンタ(0..m_dino_counter_max)。add_thresh 以上で taint。
   };
   std::deque<dino_entry_t> m_dino_table;
   const UInt64 m_dino_table_size;           // 最大エントリ数(0=無制限)
   UInt64 m_dino_table_adds;                 // 統計: 新規エントリ push 総数
   UInt64 m_dino_table_evictions;            // 統計: FIFO 満杯による pop_front 総数(=容量不足の指標)
   UInt64 m_dino_table_evict_armed;          // 統計: taint 到達済み(counter>=add_thresh)のまま evict された数(=学習の取りこぼし)
   UInt64 m_dino_ooo_adds;
   // (2026-07-22) キャッシュミス飽和メトリックを使うか。既定 true(従来)。
   //   false にすると trigger の登録条件が「ポートの空き & ready-but-blocked」だけになる。
   //   gate する箇所は 3 つ: ①taint 記帳(in-flight count) ②trigger table 登録/ignore
   //   ③hit-removal。当初 ①だけを切って「ミス飽和を消した」と誤認した経緯があるため、
   //   1 フラグで全経路を制御する(config: default_inorder_miss_trigger)。
   const bool m_cfg_dino_miss_trigger;
   // (2026-07-22) ベクトル演算も「ready & ポート空き」で trigger 学習する。既定 false。
   const bool m_cfg_dino_arith;
   const int  m_vecarith_occ;   // 演算1命令のパイプ占有 cyc = vlen/dlen
   // (2026-07-30) two-port 利用率 gate: vec-mem / vec-arith のどちらかの window 利用率が
   //   閾値(%)以上=飽和なら port-slack トリガを抑止する。ready-blocked counter
   //   (per-instruction ready 時刻)を置換する HW 簡素化版。既定 false=現行(ready-blocked)。
   const bool m_cfg_util_gate;
   const int  m_util_gate_pct;   // 飽和とみなす利用率(%)。既定 95
   const int  m_util_low;        // (2026-07-30) 登録の contention 下限(%)。ポート利用率がこれ未満=latency律速→登録しない。既定 50
   const int  m_util_win;        // 利用率 window 幅(cyc)。既定 64
   // (2026-07-30) 飽和 deactivate + 周期再プローブ: 飽和下で fire したエントリを N 回で ignore、
   //   自然な解除条件が無いので M 命令ごとに sat_deact エントリを一斉再アクティブ化して再判定。
   const int  m_util_sat_deact_hits;  // 飽和下 fire 何回で deactivate。既定 2000
   const int  m_util_reprobe_period;  // 何命令ごとに再プローブ(全 sat_deact 解除)。既定 50000
   const bool m_util_arith_gate;      // true=mem/arith 両ポート飽和で抑止 / false=mem のみ(既定)。arith 飽和は OoO 有益なこともある。
   const bool m_cfg_dep_exclude;      // (2026-07-30) 依存 in-order 化(RMT)子孫を port-slack で OoO しない exclusion。build8 既定 true。
   const bool m_cfg_sat_deact;        // (2026-07-30) 飽和下 fire で port-slack エントリを deactivate。build8 は OFF(既定 false)。axpy VLDQ 削減用の実験機能。
   const bool m_cfg_dep_exclude_reg;  // (2026-07-30) 登録時にアドレス source が OoO 依存(未ready)なロードを bumpDinoScore しない。graph gather の過剰登録/有害OoOを断つ。既定 true。
   UInt64 m_util_reprobe_ctr = 0;
   // (2026-07-22) trigger 登録の由来を PC 別に切り分ける計装。
   //   add_by_miss = ①ミス飽和のみで登録 / add_by_dino = ⑤ポート空きが関与して登録 /
   //   hit_rm = hit-removal で削除。vluxei が⑤で登録され①のhit-removalで消されているかを見る。
   std::unordered_map<UInt64,UInt64> m_dbg_add_by_miss;
   std::unordered_map<UInt64,UInt64> m_dbg_add_by_dino;
   std::unordered_map<UInt64,UInt64> m_dbg_hit_rm;
   std::unordered_map<UInt64,UInt64> m_dbg_fire;     // trigger として発火(フラグを撒いた)回数
   std::unordered_map<UInt64,UInt64> m_dbg_ignored;  // ignore を立てられた(=被無効化)回数
   // (2026-07-21) ベクトル演算命令にも選択的 OoO 化を適用する。既定 false(従来=ロードのみ)。
   int getDinoScore(UInt64 pc){
      for (auto &e : m_dino_table) if (e.pc == pc) return e.counter;
      return 0;   // 未登録(または evict 済み)= 学習値ゼロ扱い
   }
   void bumpDinoScore(UInt64 pc,int d){
      for (auto &e : m_dino_table) {
         if (e.pc == pc) {
            e.counter += d;
            if (e.counter >  m_dino_counter_max) e.counter =  m_dino_counter_max;
            if (e.counter < -m_dino_counter_max) e.counter = -m_dino_counter_max;
            return;
         }
      }
      // 未登録 PC: 新規エントリを確保する。満杯なら FIFO で最古を追い出す。
      if (m_dino_table_size != 0 && m_dino_table.size() >= m_dino_table_size) {
         if (m_dino_table.front().counter >= m_dino_add_thresh) m_dino_table_evict_armed++;
         m_dino_table.pop_front();
         m_dino_table_evictions++;
      }
      int c = d;
      if (c >  m_dino_counter_max) c =  m_dino_counter_max;
      if (c < -m_dino_counter_max) c = -m_dino_counter_max;
      m_dino_table.push_back({pc, c});
      m_dino_table_adds++;
   }
   const bool m_cfg_backedge_recency_clear;  // (2026-07-13) 後方分岐(loop back-edge)で trigger table の recency を全クリア。aging 撤去に伴い recency reset をこれに一本化(発火で MAX→back-edge で 0=現在の反復内で発火済み)。既定 true。
   const bool m_cfg_trigger_hit_removal;  // (2026-07-13) vec load の飽和カウンタがヒット優勢(<= -threshold)に転じたら trigger table から降格削除。バースト誤登録の永続化を防ぐ本来の設計意図。既定 true(config reserveflow_trigger_hit_removal=false で無効化可)。
   const bool m_cfg_trigger_hit_removal_ignore_aware;  // (2026-07-14) hit-removal を ignore 対応化(AB2)。A: ignore 中エントリは削除しない。B'': hit-removal 時に ignore=true のエントリを un-ignore(recency ゲート撤去=バグ修正込み)。既定 true。
   const bool m_cfg_trigger_hyst;  // (2026-07-13) trigger table メンバシップのヒステリシス。有効時 add/miss検出/hit-removal を飽和端 ±4 に広げ、閾値±2跨ぎで振動する bimodal load の churn を抑制。既定 false(実験用)。
   const int m_cfg_hit_removal_threshold;  // (2026-07-13) hit-removal 側だけのヒステリシス閾値。removal は counter <= -this で発火。深くするほど removal しにくい(bimodal load を定着させる)。既定=m_MISS_RATE_THRESHOLD(2)。counter range は reserveflow_sat_range で拡張。
   const bool m_cfg_trigger_l1_only;  // (2026-07-14) 飽和カウンタの hit 判定を L1 ヒットのみに(L2 hit は miss 扱い)。既定 false(=L1+L2 hit)。hpcg 0x1cfec のような L1 低ヒット・L2 高ヒットの load を trigger 化するため。
   const bool m_cfg_hit_removal_deactivate;  // (2026-07-25) hit-removal で erase せず ignore=true に非アクティブ化(エントリと ignore 状態を保持、erase→re-add churn を回避)。ミス優勢復帰で ignore=false に再活性。既定 false。

   bool m_show_rob;

   PriorityManager *m_priority_manager;
   void manageInstructionReserve (RobEntry *entry);
   void manageInstructionReserveVecPriority(RobEntry *entry);
   void manageInstructionReserveVecAll(RobEntry *entry);
   void manageInstructionRegisterFlowAnalysis(RobEntry *entry);

   void manageInstructionParOOO2(RobEntry *entry);
   void updateParOOO2VecWriteFIFO(RobEntry *entry);
   void logMemAccessFootprintCsv(const DynamicMicroOp &uop, UInt64 address);

   typedef struct {
      UInt64 pc;
      dl::Decoder::decoder_reg dest_reg;
   } vec_reg_hist_entry_t;
   const size_t m_MAX_VECTOR_REG_HISTORY_SIZE;
   std::deque<vec_reg_hist_entry_t> m_vect_dest_reg_table;
   const size_t m_BACKWORD_DEP_TABLE_SIZE;
   std::deque<UInt64> m_backward_dep_table;

   void RemovePriorityQueue (RobEntry *entry);
   void PropagateHighPriorityBackward (const MicroOp* uop);
   void PropagatePriorityFromForward (RobEntry *entry);

   void manageInstructionParOOO(RobEntry *entry);
   void manageInstructionStatic(RobEntry *entry);
   void manageInstructionNWindow(RobEntry *entry);

   // VecReserveNWindow用のデータ構造
   typedef struct {
      UInt64 pc;
      bool is_vec_load;  // ベクトルロード命令かどうか
   } vec_inst_entry_t;
   std::deque<vec_inst_entry_t> m_vec_inst_history; // 全ベクトル命令のPC履歴（プログラムオーダ）
   const size_t m_VEC_INST_HISTORY_SIZE = 64;
   const SInt8 m_MISS_RATE_THRESHOLD = 2; // キャッシュミス率判定の閾値（飽和カウンタ）

   SInt8 m_reserve_nwindow_ordering_counter; // リオーダリング禁止カウンタ
   std::set<UInt64> m_nwindow_ino_trigger_table; // リオーダリングトリガーのPC集合. 最大で8エントリまでとする. 最初に挿入されたものを削除する.
   std::set<UInt64> m_backward_branch_table; // 前方向分岐命令のPC集合（次の命令で判定されたもの）
   bool m_pending_branch_check; // 分岐命令が待機中かどうか（次の命令で判定するために一時保存）
   UInt64 m_pending_branch_pc; // 分岐命令のPC（次の命令で判定するために一時保存）
   SInt8 m_RESERVE_NWINDOW_ORDERING_COUNTER_INIT; // リオーダリング禁止カウンタの初期値

   const bool m_mem_access_heatmap;
   FILE *m_mem_access_fp = NULL;
   bool m_mem_access_header_written = false;
   const bool m_enable_vector_trace;

  // ReserveFlow: キャッシュミスベクトルロード命令のPCテーブル（FIFO）
  static const UInt8 RECENCY_MAX = 7;  // 3-bit decay(aging)counter の初期値(reset-on-use)
  struct regflow_trigger_entry_t {
     UInt64 pc;
     bool ignore;
     UInt8 recency;
     bool dino_origin;  // (2026-07-22) ⑤ポート空きで登録されたエントリ。hit-removal(ミス駆動)の対象外にする。     // (2026-07-11) 最近性 aging counter(0..RECENCY_MAX)。ベクトル命令(uop->last)デコード毎に -1、発火時 RECENCY_MAX に reset。>0 の間「最近実行」= 祖先無効化(ignore)の対象。
     bool deactivated;  // (2026-07-25) hit_removal_deactivate モードで hit-removal により ignore=true 非アクティブ化されたエントリの印。祖先無効化(gather による ignore=true)と区別し、ミス優勢復帰時の再アクティブ化はこの印が立つエントリのみに限定する(祖先無効化された上流 vle を誤って復活させない)。
     UInt32 sat_hits;   // (2026-07-30) util_gate: 飽和下で fire した回数。閾値超で ignore=true(sat_deact)。
     bool sat_deact;    // (2026-07-30) util_gate による飽和 deactivate の印。周期再プローブで解除する対象。
  };  // (2026-07-12) item-C machinery 撤去に伴い inorder_ok / anc_suppressed フィールドを削除
  std::deque<regflow_trigger_entry_t> m_regflow_ino_trigger_table;  // ignore=true の場合は無視フラグが立っている
  const UInt64 m_trigger_table_size;  // (2026-07-11) Trigger Table 最大エントリ数(config: trigger_table_size, 既定8)。満杯で FIFO evict。

  // (2026-07-11) Trigger Table 検証用インスツルメンテーション(sim.stats へ出力)。
  //   ハッシュ表化する前に、現 deque のまま ①サイズ十分性(FIFO eviction) ②仮想 direct-mapped
  //   (size=m_trigger_hash_probe_size)の衝突率 ③recency/ignore 動作 を bfs_urand 等で実測する。
  // (2026-11-14) vreg lifetime limit study: commit 時に命令単位で dispatch/issue/done/commit と vec src/dst を出力
  FILE *m_vlife_fp = nullptr;
  UInt64 m_vlife_seq0=0, m_vlife_d0=0, m_vlife_i0=0, m_vlife_i1=0, m_vlife_c0=0, m_vlife_c1=0, m_vlife_nuop=0;
  int m_vlife_rsv=0, m_vlife_nrm=0;
  std::vector<std::string> m_vlife_src, m_vlife_dst;
  void vlifeTrace(RobEntry *entry);
  // (2026-11-14) delayed allocation: ベクトル物理レジスタを dispatch でなく issue 時に確保 (alloc_none 専用)
  bool m_vec_alloc_at_issue = false;
  UInt64 m_vec_alloc_reserve = 1;          // 最古の未割当グループ専用に残す本数 (デッドロック回避)
  UInt64 m_oldest_unalloc_seq = UINT64_MAX; // doIssue パス開始時に計算する最古の未割当 vec-dest グループ
  UInt64 m_vreg_issue_block = 0;           // レジスタ不足で issue を見送った回数
  UInt64 m_vreg_issue_reserve_used = 0;    // 予約枠で確保した回数
  bool vregTryAllocAtIssue(uint64_t idx);
  // (2026-11-14) 1本化(single-use reuse): issue 時、ソース値 V が「読み手がちょうど自分 1 つ」かつ
  //   「V の上書き命令 K が rename 済み(以後新たな読み手は来ない)」なら、自分の結果を V の物理レジスタに書き、
  //   新規確保しない(commit でも解放しない)。要素単位の命令に限る。vec_alloc_at_issue 前提。
  //   精密例外/投機回復は考慮しない(trace 駆動で誤パス無し)。
  bool m_vec_reuse = false;
  UInt64 m_vreg_reuse = 0;                 // 1本化した命令数
  UInt64 m_vreg_reuse_inplace = 0;         // うち in-place(K==自分)
  struct VVal { uint32_t readers; bool killed; bool reused; UInt64 killer; };
  struct VGrp { std::vector<UInt64> src; std::vector<int> dst; std::vector<UInt64> killed; bool elig; };
  std::unordered_map<UInt64, VVal> m_vval;  // 値 ID(=書き込み命令の first seq / 初期値は 1<<62|k) -> 情報
  std::unordered_map<UInt64, VGrp> m_vgrp;  // in-flight vec 命令(first seq) -> ソース値・宛先
  UInt64 m_vcur[32];                        // アーキ vreg -> 現在の値 ID
  UInt64 m_vdisp_grp = UINT64_MAX, m_vcommit_grp = UINT64_MAX;
  std::unordered_set<UInt64> m_reuse_grp;   // 1本化した命令(first seq)
  void vreuseDispatch(RobEntry *entry);
  bool vreuseTry(RobEntry *first);
  bool vreuseCommit(RobEntry *entry);       // true = このエントリのレジスタ解放をスキップ
  const UInt64 m_trigger_hash_probe_size;        // シャドウ直接マップ表サイズ(衝突計測用, config 可変)
  std::vector<UInt64> m_trigger_hash_shadow;     // index=hash(pc)%N -> 最後に見た PC(0=空)
  UInt64 m_trigger_table_adds = 0;               // 新規エントリ push 総数
  UInt64 m_trigger_table_evictions = 0;          // FIFO 満杯による pop_front 総数(=deque サイズ不足の指標)
  UInt64 m_trigger_table_hit_removals = 0;       // (2026-07-13) ヒット転化(counter<=-threshold)による降格削除の総数
  UInt64 m_trigger_ignore_cleared_on_gather_removal = 0;  // (2026-07-13) B'': hit-removal 時に un-ignore した vle エントリの総数
  UInt64 m_trigger_hash_lookups = 0;             // シャドウ表 index 参照回数(=install 回数)
  UInt64 m_trigger_hash_collisions = 0;          // 別 PC が同 index を占有していた回数(=size N の衝突)
  UInt64 m_trigger_ignore_set = 0;               // ignore=true をセットした総数(ハザード+祖先)
  UInt64 m_trigger_recency_reset = 0;            // recency を MAX に reset した回数(=発火)
  UInt64 m_trigger_recency_decay_ticks = 0;      // recency 全体 -1 を打った回数(=ベクトル命令数)
  UInt64 m_trigger_backedge_recency_clears = 0;  // (2026-07-12) backedge-recency-clear: 後方分岐で recency 全クリアした回数
  UInt64 m_trigger_suppress_recency_nonzero = 0; // 祖先抑制判定で recency>0(=抑制した)候補数
  UInt64 m_trigger_suppress_recency_zero = 0;    // 祖先抑制判定で recency==0(=decay で抑制せず)候補数
  void probeTriggerHashShadow(UInt64 pc);        // install 時にシャドウ表で衝突を計測

  // (2026-07-11) false in-order 計装: in-order 化した vec 命令のうち「全オペランド ready で
  //   OoO なら発行できたのに、RS 先頭でない(古い命令が発行不可)ため in-order で潰された」数。
  //   命令単位(First uop)・1命令1回(RobEntry.lost_ooo_counted で重複防止)。分母は num_vecinst_reserve。
  UInt64 m_vec_inorder_lost_ooo = 0;
  // (2026-07-16) 容量ベース criticality 計測: lost-OoO(ready+in-order-blocked)が起きた際に、
  //   そのサイクルで issue スロットに空きがあったか(num_issued<dispatchWidth=バブル)を分離計測する。
  //   レイテンシ律速(streamcluster)は空きスロット多=OoO で埋められる、リソース律速(AXPY)は空き少。
  UInt64 m_lost_ooo_free_slot = 0;   // lost-OoO かつ issue スロット空き(バブル)
  UInt64 m_lost_ooo_full_slot = 0;   // lost-OoO だが issue スロット飽和
  // (2026-07-16) ベクトルメモリパイプ混雑度: 前回の *vec load/store* 発行からの間隔(cyc)を、
  //   vec load 発行時にヒストグラム化。load と store は同じ VLSU/L1D パイプを共有するので、
  //   両方を含めた「共有パイプが直前に遊んでいたか」を見る。レイテンシ律速(streamcluster)は
  //   大きな隙間、リソース律速(AXPY: load+store でパイプ飽和)は密=小さい隙間、を検証する。
  UInt64 m_last_vecmem_issue_cyc = 0;
  // (2026-07-19) vec-mem ポートが空く(=最後の uop 占有終了)時刻。全 vec-mem uop 発行毎に cyc+OCC で更新。
  //   selective-inorder の「真のアイドル gap」= 命令 first-uop 発行cyc − この値(前命令 last-uop の占有終了)。
  //   1命令が複数uopで OCC ずつポートを占有する事実を反映し、axpy(密)の誤発火を防ぐ。
  UInt64 m_vecmem_port_free_cyc = 0;
  // (2026-07-22) ベクトル演算パイプの解放時刻。vec load と同じ「ready & ポート空き」で
  //   演算命令も trigger table に登録する(ポリシーA)。arith_keep_ooo(子孫規則の上書き)は
  //   使わない: trigger table 経由なら ignore で上流を無効化し、演算が OoO 起点になり
  //   その子孫は in-order に落ちる(pr の縮約 recurrence を守れる)。
  UInt64 m_vecarith_port_free_cyc = 0;

  // (2026-07-30) two-port 利用率 gate 用。各ポート累積 busy cyc + 直近 window の利用率(%)。
  //   busy_total は uop 発行毎に OCC を加算。window 境界(m_util_win cyc)ごとに直近利用率を確定。
  UInt64 m_vecmem_busy_total = 0;
  UInt64 m_vecarith_busy_total = 0;
  UInt64 m_util_win_start_cyc = 0;
  UInt64 m_util_win_mem_busy0 = 0;
  UInt64 m_util_win_arith_busy0 = 0;
  int m_last_mem_util_pct = 0;
  int m_last_arith_util_pct = 0;
  bool m_util_warmed = false;   // 最初の window が確定するまで false(warmup 中は抑止=spurious 昇格防止)
  // (2026-07-30) デバッグ: 飽和判定の実測。ps_tot=判定回数, ps_sat=飽和(抑止)回数, max_*=直近利用率の最大。
  UInt64 m_dbg_ps_tot = 0;
  UInt64 m_dbg_ps_sat = 0;
  UInt64 m_dbg_max_mem_util = 0;
  UInt64 m_dbg_max_arith_util = 0;

  // (2026-07-30) window 幅を跨いだら直近利用率(%)を確定し window をリセット。busy 加算点で呼ぶ。
  inline void updateUtilWindow(UInt64 cyc) {
    if (m_util_win_start_cyc == 0) {   // 初回: window 起点を実 cyc に初期化(巨大 span で util≈0 を防ぐ)。
      m_util_win_start_cyc = cyc;
      m_util_win_mem_busy0 = m_vecmem_busy_total;
      m_util_win_arith_busy0 = m_vecarith_busy_total;
      return;
    }
    if (cyc >= m_util_win_start_cyc + (UInt64)m_util_win) {
      UInt64 span = cyc - m_util_win_start_cyc;
      if (span > 0) {
        m_last_mem_util_pct   = (int)((m_vecmem_busy_total  - m_util_win_mem_busy0)  * 100 / span);
        m_last_arith_util_pct = (int)((m_vecarith_busy_total - m_util_win_arith_busy0) * 100 / span);
        m_util_warmed = true;
      }
      m_util_win_start_cyc = cyc;
      m_util_win_mem_busy0 = m_vecmem_busy_total;
      m_util_win_arith_busy0 = m_vecarith_busy_total;
      if ((UInt64)m_last_mem_util_pct   > m_dbg_max_mem_util)   m_dbg_max_mem_util   = m_last_mem_util_pct;
      if ((UInt64)m_last_arith_util_pct > m_dbg_max_arith_util) m_dbg_max_arith_util = m_last_arith_util_pct;
    }
  }
  // どちらかのポートが飽和(直近 window 利用率 >= 閾値)なら true = port-slack トリガ抑止。
  //   warmup 中(最初の window 未確定)は true=抑止して spurious 昇格を防ぐ。
  inline bool portsSaturated() const {
    if (!m_util_warmed) return true;
    return (m_last_mem_util_pct >= m_util_gate_pct) || (m_last_arith_util_pct >= m_util_gate_pct);
  }

  UInt64 m_vld_gap_le2 = 0;      // 間隔 <=2(密)
  UInt64 m_vld_gap_3to8 = 0;     // 3..8
  UInt64 m_vld_gap_9to20 = 0;    // 9..20
  UInt64 m_vld_gap_21to50 = 0;   // 21..50
  UInt64 m_vld_gap_gt50 = 0;     // >50(大きな隙間=レイテンシ待ち)

   // VecReserveHitFlow: キャッシュヒット率に応じたトリガと逆依存テーブル
   const size_t m_PAROOO2_TRIGGER_TABLE_SIZE = 8;
   std::deque<UInt64> m_parooo2_trigger_table;      // 高ヒット率トリガ命令のPCテーブル
   std::deque<UInt64> m_parooo2_backward_dep_table; // 逆依存テーブル（高優先度伝搬用）
  struct parooo2_vec_write_entry_t {
     UInt64 pc;
     std::vector<dl::Decoder::decoder_reg> dest_regs;
  };
  const size_t m_PAROOO2_VEC_WRITE_FIFO_SIZE = 64;
  std::deque<parooo2_vec_write_entry_t> m_parooo2_vec_write_fifo;

   void UpdateNWindowTriggerTable(UInt64 pc);
   void ClearNWindowTriggerTable(UInt64 pc) {
      if (m_nwindow_ino_trigger_table.find(pc) != m_nwindow_ino_trigger_table.end()) {
         m_nwindow_ino_trigger_table.erase(pc);
         // Trigger Tableが更新されたので、一覧を表示
         printNWindowTriggerTable();
      }
   }
   void printNWindowTriggerTable();
   void clearReorderingTriggerTable() {
      m_nwindow_ino_trigger_table.clear();
   }


public:

   RobTimer(Core *core, PerformanceModel *perf, const CoreModel *core_model, int misprediction_penalty, int dispatch_width, int window_size);
   ~RobTimer();

   boost::tuple<uint64_t,SubsecondTime> simulate(const std::vector<DynamicMicroOp*>& insts);
   void synchronize(SubsecondTime time);



  static SInt64 hookRoiBegin(UInt64 object, UInt64 argument) {
    ((RobTimer*)object)->roiBegin(); return 0;
  }

  static SInt64 hookRoiEnd(UInt64 object, UInt64 argument) {
    ((RobTimer*)object)->roiEnd(); return 0;
  }

  void roiBegin() {
    m_roi_started = true;
  }

  void roiEnd() {
    std::cout << "CycleTrace " << std::dec << SubsecondTime::divideRounded(now, now.getPeriod()) << '\n';
    // std::cout << "CycleTrace End\n";
    m_enable_o3 = 0;
  }

   static SInt64 hookSetVL(UInt64 object, UInt64 argument) {
      MagicServer::MagicMarkerType *args = (MagicServer::MagicMarkerType *)argument;

      size_t vl = args->arg0;
      size_t vtype = args->arg1;
      size_t vsize = 8 << ((vtype >> 3) & 0x07);
      size_t vlmul = (vtype & 0x07) + 1;
      ((RobTimer *)object)->m_rob_contention->setvl(vl);
      ((RobTimer *)object)->m_rob_contention->setvtype(vsize, vlmul);

      // std::cout << "Set VL = " << vl << ", vsize = " << std::dec << vsize << ", " << "vlmul = " << vlmul << '\n';
      return 0;
   }

   void propagatePriInst (RobEntry *entry, pri_upd_result_t result);

   bool isPriInst (UInt64 pc) {
      return std::find (pri_insts.begin(), pri_insts.end(), pc) != pri_insts.end();
   }

   bool isPriInst (DynamicMicroOp &uop) {
      UInt64 pc = uop.getMicroOp()->getInstruction()->getAddress();
      return isPriInst (pc);
   }

   MemStatsManager *m_mem_stats;

   // std::unordered_map<UInt64, std::pair<UInt64, UInt64>> m_mem_stats;  // first: PC, second: <Inst Count, Latency Total>
   // void UpdateMemStats (UInt64 pc, UInt64 latency) {
   //    auto &entry = m_mem_stats[pc];
   //    entry.first++;  // 命令数をインクリメント
   //    entry.second += latency;  // 遅延時間を累計
   //    ROB_DEBUG_PRINTF("Updated Mem Status: PC=%08lx, Num=%ld, Average=%f\n",
   //                      pc, entry.first, static_cast<float>(entry.second) / entry.first);
   // }

   std::unordered_map<UInt64, std::pair<UInt64, UInt64>> m_ino_stats;  // first: PC, second: <Whole Count, Inorder Count>
   std::vector <UInt64> nonpri_insts;
   std::vector <UInt64> pri_insts;

   void UpdateInorderStats (UInt64 pc, bool executed_inorder) {
      auto ino_it = m_ino_stats.find(pc);
      if (ino_it == m_ino_stats.end()) {
         // Not found
         m_ino_stats.insert(std::make_pair(pc, std::make_pair(static_cast<UInt64>(executed_inorder), 1)));
         ROB_DEBUG_PRINTF ("Updated: PC=%08lx, new\n", pc);
      } else {
         if (executed_inorder) {
            (ino_it->second).first++;
         }
         (ino_it->second).second++;
         ROB_DEBUG_PRINTF ("Updated: PC=%08lx, InOrder=%ld, Total=%ld\n", ino_it->first, ino_it->second.first, ino_it->second.second);
      }

      // // Dump All Lists
      // for (auto ino: m_ino_stats) {
      //    ROB_DEBUG_PRINTF ("List: PC=%08lx, InOrder=%ld, Total=%ld\n", ino.first, ino.second.first, ino.second.second);
      // }
   }

   // findNonPriInsts:
   // Lookup most in-ordered issued instruction
   UInt64 findNonPriInsts () {
      float max_ino_rate = 0.0;
      UInt64 max_pc = 0;
      for (auto ino: m_ino_stats) {
         if (std::find (nonpri_insts.begin(), nonpri_insts.end(), ino.first) != nonpri_insts.end()) {
            continue;
         }
         float rate = static_cast<float>(ino.second.first) / ino.second.second;
         if (max_ino_rate < rate) {
            max_ino_rate = rate;
            max_pc = ino.first;
         }
      }

      if (max_pc != 0) {
         fprintf (stderr, "%ld : Lack of physical registers: findInorder PC=%08lx, Rate = %f\n", now.getCycleCount(), max_pc, max_ino_rate);
      }
      //

      // LOG_ASSERT_ERROR(max_pc != 0, "Valid PC should be selected.");
      return max_pc;
   }

   void AddNonPriInsts (UInt64 pc) {
      // すでにPriInstに入っているものはNonPriには入れない
      if (std::find (pri_insts.begin(), pri_insts.end(), pc) != pri_insts.end()) {
         return;
      }
      if (std::find (nonpri_insts.begin(), nonpri_insts.end(), pc) == nonpri_insts.end()) {
         nonpri_insts.push_back (pc);
         ROB_DEBUG_PRINTF ("AddNonPriInsts PC=%08lx\n", pc);
         fprintf (stderr, "Add NonPriInsts PC=%08lx\n", pc);
      }

      return;
   }

   bool IsNonPriInsts (UInt64 pc) {
      return std::find (nonpri_insts.begin(), nonpri_insts.end(), pc) != nonpri_insts.end();
   }

   void AddPriInsts (UInt64 pc) {
      if (std::find (pri_insts.begin(), pri_insts.end(), pc) == pri_insts.end()) {
         pri_insts.push_back (pc);
         fprintf (stderr, "  AddPriInsts PC=%08lx\n", pc);
      }

      // ROB_DEBUG_PRINTF ("AddPriInsts PC=%08lx\n", pc);

      return;
   }

   // 型エイリアスを定義
   //                            pc,     priority,                         Exec latency, Exec count     LPIQ latency, LPIQ count,  assembly
   using StatsEntry = std::tuple<UInt64, PriorityManager::inst_priority_t, uint32_t,     uint32_t,      uint32_t,     uint32_t,    String>; // latency と count を保持
   // 統計情報を格納するグローバルリスト
   std::vector<StatsEntry> m_vec_stats_list;

   void UpdateVectorLatencyStats (DynamicMicroOp *uop)
   {
      PriorityManager::inst_priority_t priority = uop->isReserveInst() ? PriorityManager::inst_priority_t::Reserve :
                                 uop->isStrongPriorityInst() ? PriorityManager::inst_priority_t::High :
                                 PriorityManager::inst_priority_t::Normal;
      UInt64 pc = uop->getMicroOp()->getInstruction()->getAddress();
      // 既存のエントリを検索
      for (auto& entry : m_vec_stats_list) {
         UInt64                           existingPc;
         PriorityManager::inst_priority_t existingPriority;
         uint32_t                         existingExecLatency;
         uint32_t                         existingExecCount;
         uint32_t                         existingLPIQLatency;
         uint32_t                         existingLPIQCount;
         String                           disassembly;

         std::tie(existingPc, existingPriority,
                  existingExecLatency, existingExecCount,
                  existingLPIQLatency, existingLPIQCount,
                  disassembly) = entry;

         if (existingPc == pc && existingPriority == priority) {
               // 既存エントリの latency を加算し、count を増やす
               std::get<2>(entry) += uop->getExecLatency();
               std::get<3>(entry) += 1;
               return;
         }
      }
      // 新規エントリを追加 (count は初期値 1)
      m_vec_stats_list.emplace_back(pc,
                             priority,
                             uop->getExecLatency(),
                             1,
                             0, 0,
                             uop->getMicroOp()->getInstruction()->getDisassembly());
   }

   void UpdateVectorLPIQStats (DynamicMicroOp *uop, UInt64 lpiq_latency)
   {
      PriorityManager::inst_priority_t priority = uop->isReserveInst() ? PriorityManager::inst_priority_t::Reserve :
                                 uop->isStrongPriorityInst() ? PriorityManager::inst_priority_t::High :
                                 PriorityManager::inst_priority_t::Normal;
      UInt64 pc = uop->getMicroOp()->getInstruction()->getAddress();
      // 既存のエントリを検索
      for (auto& entry : m_vec_stats_list) {
         UInt64          existingPc;
         PriorityManager::inst_priority_t existingPriority;
         uint32_t        existingExecLatency;
         uint32_t        existingExecCount;
         uint32_t        existingLPIQLatency;
         uint32_t        existingLPIQCount;
         String          disassembly;

         std::tie(existingPc, existingPriority,
                  existingExecLatency, existingExecCount,
                  existingLPIQLatency, existingLPIQCount,
                  disassembly) = entry;

         if (existingPc == pc && existingPriority == priority) {
               // 既存エントリの latency を加算し、count を増やす
               std::get<4>(entry) += lpiq_latency;
               std::get<5>(entry) += 1;
               return;
         }
      }
      // 新規エントリを追加 (count は初期値 1)
      m_vec_stats_list.emplace_back(pc,
                             priority,
                             0, 0,
                             lpiq_latency, 1,
                             uop->getMicroOp()->getInstruction()->getDisassembly());
   }

   void generateVectorStats ();

   // ベクトル命令の実行フロートレース
   VectorIssueTracer *m_vector_issue_tracer;

};

#endif /* ROBTIMER_H_ */
