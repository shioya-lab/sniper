/*
 * This file is covered under the Interval Academic License, see LICENCE.academic
 */

#include "rob_timer.h"

#include "priority_manager.hpp"
#include "tools.h"
#include "stats.h"
#include "config.hpp"
#include "core_manager.h"
#include "simulator.h"
#include "itostr.h"
#include "rob_timer_vector_trace.h"
#include "performance_model.h"
#include "core_model.h"
#include "rob_contention.h"
#include "instruction.h"

#include <iostream>
#include <sstream>
#include <iomanip>
#include <cstdint>
#include <cstdio>
#include <set>
#include <algorithm>
#include <string>

#define LPIQ_SIZE  (1024) * 8
#define MAX_CACHE_MISS_TABLE_SIZE 8

// Define to get per-cycle printout of dispatch, issue, writeback stages
// #define DEBUG_PERCYCLE
//#define STOP_PERCYCLE

// Define to not skip any cycles, but assert that the skip logic is working fine
//#define ASSERT_SKIP

#define TO_STRING(VariableName) # VariableName

RobTimer::RobTimer(
         Core *core, PerformanceModel *_perf, const CoreModel *core_model,
         int misprediction_penalty,
         int dispatch_width,
         int window_size)
      : dispatchWidth(dispatch_width)
      , commitWidth(Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/commit_width", core->getId()))
      , windowSize(window_size) // windowSize = ROB length = 96 for Core2
      , robHwSize (([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getInt("perf_model/core/interval_timer/rob_hw_size"); return (val == 0) ? static_cast<UInt64>(UINT64_MAX) : val; })())
      , rsEntries(Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/rs_entries", core->getId()))
      , misprediction_penalty(misprediction_penalty)
      , m_store_to_load_forwarding(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/store_to_load_forwarding", core->getId()))
      , m_no_address_disambiguation(!Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/address_disambiguation", core->getId()))
      , inorder(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/in_order", core->getId()))
      , vector_inorder(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/vector_inorder", core->getId()))
      , lsu_inorder(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/lsu_inorder", core->getId()))
      , v_to_s_fence(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/v_to_s_fence", core->getId()))
      , m_gather_scatter_merge(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/gather_scatter_merge", core->getId()))
      , m_vec_preload(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/vec_preload", core->getId()))
      , m_konata_count_max(Sim()->getCfg()->getIntArray("general/konata_count_max", core->getId()))
      , m_konata_count(0)
      , m_core(core)
      , rob(window_size + 255)
      , m_num_in_rob(0)
      , m_rs_entries_used(0)
      , m_rob_contention(
         Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/issue_contention", core->getId())
         ? core_model->createRobContentionModel(core)
         : NULL)
      , m_roi_started(false)
      , m_enable_o3 (Sim()->getCfg()->getBoolArray("log/enable_o3_log", m_core->getId()))
      , m_enable_kanata (Sim()->getCfg()->getBoolArray("log/enable_kanata_log", m_core->getId()))
      , m_active_o3_gen (false)
      , m_active_kanata_gen (false)
      , m_get_konata_whole (Sim()->getCfg()->getBoolArray("log/get_konata_whole", m_core->getId()))
      , now(core->getDvfsDomain())
      , frontend_stalled_until(SubsecondTime::Zero())
      , in_icache_miss(false)
      , last_store_done(SubsecondTime::Zero())
      , load_queue("rob_timer.load_queue", core->getId(), ([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_loads", core->getId()); return (val == 0) ? static_cast<UInt64>(1024) : val; })())
      , store_queue("rob_timer.store_queue", core->getId(), ([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_stores", core->getId()); return (val == 0) ? static_cast<UInt64>(1024) : val; })())
      , vec_load_queue (([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getInt("perf_model/core/rob_timer/outstanding_vec_loads"); return (val == 0) ? static_cast<UInt64>(UINT64_MAX) : val; })())
      , vec_store_queue(([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getInt("perf_model/core/rob_timer/outstanding_vec_stores"); return (val == 0) ? static_cast<UInt64>(UINT64_MAX) : val; })())
      , vec_store_queue_max(([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getInt("perf_model/core/rob_timer/outstanding_vec_stores"); return (val == 0) ? static_cast<UInt64>(UINT64_MAX) : val; })())
      , scalar_load_queue (([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_loads", core->getId()); return (val == 0) ? static_cast<UInt64>(1024) : val; })())
      , scalar_store_queue(([core]() -> UInt64 { UInt64 val = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_loads", core->getId()); return (val == 0) ? static_cast<UInt64>(1024) : val; })())
      , m_cfg_bloom_filter(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/bloom_filter", 0))
      , m_cfg_vldq_assign_inorder(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/vldq_assign_inorder", 0))
      , m_vlen(Sim()->getCfg()->getIntArray("general/vlen", core->getId()))
      , nextSequenceNumber(0)
      , will_skip(false)
      , time_skipped(SubsecondTime::Zero())
      , enable_rob_timer_log(Sim()->getCfg()->getBoolArray("log/enable_rob_timer_log", core->getId()))
      , enable_reserve_log(Sim()->getCfg()->getBoolArray("log/enable_reserve_log", core->getId()))
      , rob_start_cycle(Sim()->getCfg()->getIntArray("log/rob_debug_start_cycle", core->getId()))
      , rob_debug_seqnumber (Sim()->getCfg()->getIntArray("log/rob_debug_seqnumber", core->getId()))
      , enable_gatherscatter_log(Sim()->getCfg()->getBoolArray("log/enable_gatherscatter_log", core->getId()))
      , registerDependencies(new RegisterDependencies())
      , memoryDependencies(new MemoryDependencies())
      , vectorDependencies(new VectorDependencies())
      , m_enable_ooo_check(Sim()->getCfg()->getBoolArray("log/enable_mem_ooo_check", core->getId()))
      , m_stop_icount(Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/stop_icount", core->getId()))
      , m_ooo_check_region(Sim()->getCfg()->getIntArray("log/mem_ooo_check_region", core->getId()))
      , perf(_perf)
      , m_cpiCurrentFrontEndStall(NULL)
      , m_mlp_histogram(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/mlp_histogram", core->getId()))
      , m_bank_info(Sim()->getCfg()->getInt("perf_model/l1_dcache/num_banks"))
      , m_vec_reserve_policy (Sim()->getCfg()->getString("perf_model/core/rob_timer/vec_reserve_policy") == "alloc_when_full" ? VecReserveWhenFull   :
			                     Sim()->getCfg()->getString("perf_model/core/rob_timer/vec_reserve_policy") == "alloc_vecparooo" ? VecReserveParOOO     :
                              Sim()->getCfg()->getString("perf_model/core/rob_timer/vec_reserve_policy") == "alloc_static"    ? VecReserveStatic     :
                              Sim()->getCfg()->getString("perf_model/core/rob_timer/vec_reserve_policy") == "alloc_simple"    ? VecReserveNWindow    :
                              Sim()->getCfg()->getString("perf_model/core/rob_timer/vec_reserve_policy") == "alloc_flow"      ? VecReserveFlow       :
                              Sim()->getCfg()->getString("perf_model/core/rob_timer/vec_reserve_policy") == "alloc_always"    ? VecReserveAlways     :
			      VecReserveNone)
      , m_last_committed_time(core->getDvfsDomain())
      , m_app(Sim()->getCfg()->getString("general/app"))
      , m_pref_target_log(strtol(Sim()->getCfg()->getStringArray("log/vec_pref_target_pc", core->getId()).c_str(), NULL, 16))
      , m_vec_store_inorder (Sim()->getCfg()->getBoolArray("research_option/vec_store_inorder", core->getId()))  // Vector Store 命令のみインオーダで実行する
      , m_cfg_default_inorder ([&]{ auto*c=Sim()->getCfg(); const char*nk="perf_model/core/rob_timer/prave2_vec_inorder_default"; const char*ok="perf_model/core/rob_timer/default_inorder"; return c->hasKey(nk)?c->getBool(nk):(c->hasKey(ok)?c->getBool(ok):false); }())  // (2026-07-25 rename: prave2_vec_inorder_default, 旧 default_inorder 後方互換) ベクトル既定 in-order+選択的 OoO。既定 false
      // (2026-07-23) 上界測定用: ここに列挙した PC は絶対に in-order 化しない(常時 OoO)。
      //   区切りは ':'(コロン)。カンマは Sniper が配列化して getString() が segfault するため不可。
      //   例: "0x15b90:0x15b94" で vsll/vluxei を強制 OoO 化 → BASE に届くか確認する。
      , m_dino_ooo_exempt_pcs ([&]{ std::unordered_set<UInt64> s;
          std::string cs = Sim()->getCfg()->hasKey("perf_model/core/rob_timer/dino_ooo_exempt_pcs") ? std::string(Sim()->getCfg()->getString("perf_model/core/rob_timer/dino_ooo_exempt_pcs").c_str()) : std::string("");
          std::string t; for (size_t i = 0; i <= cs.size(); i++) {
            if (i == cs.size() || cs[i] == ':' || cs[i] == ',') {
              if (!t.empty()) s.insert(strtoull(t.c_str(), NULL, 16));
              t.clear();
            } else t.push_back(cs[i]);
          } return s; }())
      , m_inflight_tainted_count (0)
      , m_portbusy_occ ([&]{ int v=Sim()->getCfg()->getInt("general/vlen"), d=Sim()->getCfg()->getInt("general/dlen"), c=Sim()->getCfg()->getInt("perf_model/l1_dcache/cache_block_size"); int a=(d>0?v/d:1), b=(d>0?c*8/d:1); int o=(a<b?a:b); return o<1?1:o; }())
      , m_dino_idle_thresh ([&]{ auto*c=Sim()->getCfg(); const char*nk="perf_model/core/rob_timer/prave2_portslack_gap_cyc"; const char*ok="perf_model/core/rob_timer/default_inorder_idle_thresh"; return c->hasKey(nk)?(int)c->getInt(nk):(c->hasKey(ok)?(int)c->getInt(ok):6); }())  // rename: prave2_portslack_gap_cyc(ポート空き gap 閾値cyc)
      , m_dino_blocked_thresh ([&]{ auto*c=Sim()->getCfg(); const char*nk="perf_model/core/rob_timer/prave2_portslack_wait_cyc"; const char*ok="perf_model/core/rob_timer/default_inorder_blocked_thresh"; return c->hasKey(nk)?(int)c->getInt(nk):(c->hasKey(ok)?(int)c->getInt(ok):6); }())  // rename: prave2_portslack_wait_cyc(ready後 blocked 閾値cyc)
      , m_dino_add_thresh ([&]{ auto*c=Sim()->getCfg(); const char*nk="perf_model/core/rob_timer/prave2_portslack_votes"; const char*ok="perf_model/core/rob_timer/default_inorder_add_thresh"; return c->hasKey(nk)?(int)c->getInt(nk):(c->hasKey(ok)?(int)c->getInt(ok):2); }())  // rename: prave2_portslack_votes(昇格に必要な学習票数)
      , m_dino_counter_max (7)
      // (2026-07-20) selective-inorder PC 表を有限化。既定 8 = ReserveFlow trigger table と同格。0 で無制限(上界測定用)。
      , m_dino_table_size (Sim()->getCfg()->hasKey("perf_model/core/rob_timer/default_inorder_table_size") ? (UInt64)Sim()->getCfg()->getInt("perf_model/core/rob_timer/default_inorder_table_size") : 8)
      , m_dino_table_adds (0)
      , m_dino_table_evictions (0)
      , m_dino_table_evict_armed (0)
      , m_dino_ooo_adds (0)
      , m_cfg_dino_arith ([&]{ auto*c=Sim()->getCfg(); const char*nk="perf_model/core/rob_timer/prave2_portslack_arith"; const char*ok="perf_model/core/rob_timer/default_inorder_arith"; return c->hasKey(nk)?c->getBool(nk):(c->hasKey(ok)?c->getBool(ok):false); }())  // rename: prave2_portslack_arith(ポート空き OoO を vec 演算にも適用)
      , m_vecarith_occ ([&]{ int v=Sim()->getCfg()->getInt("general/vlen"), d=Sim()->getCfg()->getInt("general/dlen"); return (d>0 && v/d>0) ? v/d : 1; }())
      , m_cfg_dino_miss_trigger ([&]{ auto*c=Sim()->getCfg(); const char*nk="perf_model/core/rob_timer/prave2_dram_miss_ooo"; const char*ok="perf_model/core/rob_timer/default_inorder_miss_trigger"; return c->hasKey(nk)?c->getBool(nk):(c->hasKey(ok)?c->getBool(ok):true); }())  // rename: prave2_dram_miss_ooo(本物の DRAM ミスで OoO=MLP)
      // (2026-07-30) two-port 利用率 gate(ready-blocked counter の置換)。既定 OFF。
      , m_cfg_util_gate (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/prave2_portslack_util_gate", false))
      , m_util_gate_pct ([&]{ auto*c=Sim()->getCfg(); const char*k="perf_model/core/rob_timer/prave2_portslack_util_pct"; return c->hasKey(k)?(int)c->getInt(k):95; }())
      , m_util_low ([&]{ auto*c=Sim()->getCfg(); const char*k="perf_model/core/rob_timer/prave2_portslack_util_low"; return c->hasKey(k)?(int)c->getInt(k):0; }())   // 既定0=無効(利用率下限は失敗のため撤回)
      , m_util_win ([&]{ auto*c=Sim()->getCfg(); const char*k="perf_model/core/rob_timer/prave2_portslack_util_win"; return c->hasKey(k)?(int)c->getInt(k):64; }())
      , m_util_sat_deact_hits ([&]{ auto*c=Sim()->getCfg(); const char*k="perf_model/core/rob_timer/prave2_portslack_sat_deact_hits"; return c->hasKey(k)?(int)c->getInt(k):2000; }())
      , m_util_reprobe_period ([&]{ auto*c=Sim()->getCfg(); const char*k="perf_model/core/rob_timer/prave2_portslack_sat_reprobe"; return c->hasKey(k)?(int)c->getInt(k):50000; }())
      , m_util_arith_gate (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/prave2_portslack_arith_gate", false))
      , m_cfg_dep_exclude (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/prave2_portslack_dep_exclude", true))   // build8: 依存 in-order 化子孫を port-slack で OoO しない。既定 ON。
      , m_cfg_sat_deact (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/prave2_portslack_sat_deact", false))   // build8: sat-deactivate OFF。既定 false。
      , m_cfg_dep_exclude_reg (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/prave2_portslack_dep_exclude_reg", true))   // 登録時の依存(未ready)除外。既定 true。
      , m_cfg_backedge_recency_clear (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/reserveflow_backedge_recency_clear", true))  // (2026-07-13) 後方分岐で trigger table recency 全クリア。aging 撤去に伴い recency reset をこれに一本化。既定 true
      , m_cfg_trigger_hit_removal (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/reserveflow_trigger_hit_removal", true))  // (2026-07-13) ヒット転化(飽和カウンタ<= -threshold)した PC を trigger table から降格削除。バースト誤登録の永続化を断つ本来の設計意図。検証で BASE 越え維持(HPCG 0.85→1.00, pr_web は微減だが BASE 超)確認済 → 既定 true。
      , m_cfg_trigger_hit_removal_ignore_aware (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/reserveflow_trigger_hit_removal_ignore_aware", true))  // (2026-07-14) hit-removal ignore対応(A:ignore中は非削除, B'':hit-removal時にignoreエントリをun-ignore=recencyゲート撤去のバグ修正込み)。AB2 として既定 true 採用。sssp/cc の churn を解消。
      , m_cfg_trigger_hyst (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/reserveflow_trigger_hyst", false))  // (2026-07-13) trigger table メンバシップのヒステリシス(add/hit-removal を ±4 に)。bimodal churn 抑制。実験用・既定false。
      , m_cfg_hit_removal_threshold (Sim()->getCfg()->hasKey("perf_model/core/rob_timer/reserveflow_hit_removal_threshold") ? (int)Sim()->getCfg()->getInt("perf_model/core/rob_timer/reserveflow_hit_removal_threshold") : (int)m_MISS_RATE_THRESHOLD)  // (2026-07-13) removal 側ヒステリシス閾値(counter<=-this で削除)。既定2。
      , m_cfg_trigger_l1_only (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/reserveflow_trigger_l1_only", false))  // (2026-07-14) 飽和カウンタ hit 判定を L1 のみに(L2 hit=miss扱い)。既定 false。
      , m_cfg_hit_removal_deactivate (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/hit_removal_deactivate", false))  // (2026-07-25) hit-removal を erase でなく ignore=true 非アクティブ化に置換。erase→re-add churn で上流 vle の ignore(祖先無効化)が失われ index 計算が in-order 化する pr_web 病理を断つ。既定 false。
      , m_MAX_VECTOR_REG_HISTORY_SIZE(Sim()->getCfg()->getInt("perf_model/core/rob_timer/vec_reg_history_size"))
      , m_BACKWORD_DEP_TABLE_SIZE( Sim()->getCfg()->getInt("perf_model/core/rob_timer/backward_dep_table_size"))
      , m_reserve_nwindow_ordering_counter(0)
      , m_pending_branch_check(false)
      , m_pending_branch_pc(0)
      , m_RESERVE_NWINDOW_ORDERING_COUNTER_INIT(Sim()->getCfg()->getInt("perf_model/core/rob_timer/reserve_nwindow_ordering_counter_init"))
      , m_mem_access_heatmap(Sim()->getCfg()->getBoolArray("log/mem_access_heatmap", core->getId()))
      , m_mem_access_fp(NULL)
      , m_mem_access_header_written(false)
      , m_enable_vector_trace (Sim()->getCfg()->getBoolArray("log/enable_vector_trace", core->getId()))
      , m_trigger_table_size(Sim()->getCfg()->hasKey("perf_model/core/rob_timer/trigger_table_size") ? Sim()->getCfg()->getInt("perf_model/core/rob_timer/trigger_table_size") : 8)  // (2026-07-11) Trigger Table 最大エントリ数(config 無ければ既定8)
      , m_trigger_hash_probe_size(Sim()->getCfg()->hasKey("perf_model/core/rob_timer/trigger_hash_probe_size") ? Sim()->getCfg()->getInt("perf_model/core/rob_timer/trigger_hash_probe_size") : 8)  // (2026-07-11) シャドウ衝突計測用の仮想 direct-mapped サイズ(config 無ければ既定8)
{
   // (2026-07-11) Trigger Table 検証カウンタの登録(sim.stats.sqlite3 に per-core で出力)
   m_trigger_hash_shadow.assign(m_trigger_hash_probe_size, 0);
   m_vec_alloc_at_issue = Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/vec_alloc_at_issue", false);
   if (Sim()->getCfg()->hasKey("perf_model/core/rob_timer/vec_alloc_reserve"))
      m_vec_alloc_reserve = Sim()->getCfg()->getInt("perf_model/core/rob_timer/vec_alloc_reserve");
   LOG_ASSERT_ERROR(!m_vec_alloc_at_issue || m_vec_reserve_policy == VecReserveNone,
                    "vec_alloc_at_issue is supported only with vec_reserve_policy=alloc_none");
   registerStatsMetric("rob_timer", core->getId(), "vreg_issue_block", &m_vreg_issue_block);
   registerStatsMetric("rob_timer", core->getId(), "vreg_issue_reserve_used", &m_vreg_issue_reserve_used);
   m_vec_reuse = Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/vec_reuse", false);
   LOG_ASSERT_ERROR(!m_vec_reuse || m_vec_alloc_at_issue, "vec_reuse requires vec_alloc_at_issue=true");
   registerStatsMetric("rob_timer", core->getId(), "vreg_reuse", &m_vreg_reuse);
   registerStatsMetric("rob_timer", core->getId(), "vreg_reuse_inplace", &m_vreg_reuse_inplace);
   for (int k = 0; k < 32; k++) {
      m_vcur[k] = (1ULL << 62) | k;
      m_vval[m_vcur[k]] = VVal{0, false, false, 0};
   }
   if (Sim()->getCfg()->hasKey("log/vec_lifetime_trace")) {
      std::string p = Sim()->getCfg()->getString("log/vec_lifetime_trace").c_str();
      if (p != "" && p != "none") {
         std::string cmd = "gzip -1 > '" + p + "'";
         m_vlife_fp = popen(cmd.c_str(), "w");
         fprintf(m_vlife_fp, "#seq pc d0 i0 i1 c0 c1 cm rsv nrm nuop dst src op\n");
      }
   }
   registerStatsMetric("rob_timer", core->getId(), "trigger_table_adds", &m_trigger_table_adds);
   registerStatsMetric("rob_timer", core->getId(), "trigger_table_evictions", &m_trigger_table_evictions);
   registerStatsMetric("rob_timer", core->getId(), "trigger_table_hit_removals", &m_trigger_table_hit_removals);
   registerStatsMetric("rob_timer", core->getId(), "trigger_ignore_cleared_on_gather_removal", &m_trigger_ignore_cleared_on_gather_removal);
   registerStatsMetric("rob_timer", core->getId(), "trigger_hash_lookups", &m_trigger_hash_lookups);
   registerStatsMetric("rob_timer", core->getId(), "trigger_hash_collisions", &m_trigger_hash_collisions);
   registerStatsMetric("rob_timer", core->getId(), "trigger_ignore_set", &m_trigger_ignore_set);
   registerStatsMetric("rob_timer", core->getId(), "trigger_recency_reset", &m_trigger_recency_reset);
   registerStatsMetric("rob_timer", core->getId(), "trigger_recency_decay_ticks", &m_trigger_recency_decay_ticks);
   registerStatsMetric("rob_timer", core->getId(), "trigger_backedge_recency_clears", &m_trigger_backedge_recency_clears);
   registerStatsMetric("rob_timer", core->getId(), "trigger_suppress_recency_nonzero", &m_trigger_suppress_recency_nonzero);
   registerStatsMetric("rob_timer", core->getId(), "trigger_suppress_recency_zero", &m_trigger_suppress_recency_zero);

   registerStatsMetric("rob_timer", core->getId(), "time_skipped", &time_skipped);

   for(int i = 0; i < MicroOp::UOP_SUBTYPE_SIZE; ++i)
   {
      m_uop_type_count[i] = 0;
      registerStatsMetric("rob_timer", core->getId(), String("uop_") + MicroOp::getSubtypeString(MicroOp::uop_subtype_t(i)), &m_uop_type_count[i]);
   }
   m_uops_total = 0;
   m_uops_x87 = 0;
   m_uops_pause = 0;
   registerStatsMetric("rob_timer", core->getId(), "uops_total", &m_uops_total);
   registerStatsMetric("rob_timer", core->getId(), "uops_x87", &m_uops_x87);
   registerStatsMetric("rob_timer", core->getId(), "uops_pause", &m_uops_pause);

   for(int i = 0; i < MicroOp::UOP_SUBTYPE_SIZE; ++i) {
      m_inst_type_count[i] = 0;
      registerStatsMetric("rob_timer", core->getId(), String("inst_") + MicroOp::getSubtypeString(MicroOp::uop_subtype_t(i)), &m_inst_type_count[i]);
   }
   m_inst_total = 0;
   registerStatsMetric("rob_timer", core->getId(), "inst_total", &m_inst_total);

   m_numSerializationInsns = 0;
   m_totalSerializationLatency = 0;

   registerStatsMetric("rob_timer", core->getId(), "numSerializationInsns", &m_numSerializationInsns);
   registerStatsMetric("rob_timer", core->getId(), "totalSerializationLatency", &m_totalSerializationLatency);

   m_totalHiddenDCacheLatency = 0;
   registerStatsMetric("rob_timer", core->getId(), "totalHiddenDCacheLatency", &m_totalHiddenDCacheLatency);

   m_numMfenceInsns = 0;
   m_totalMfenceLatency = 0;

   registerStatsMetric("rob_timer", core->getId(), "numMfenceInsns", &m_numMfenceInsns);
   registerStatsMetric("rob_timer", core->getId(), "totalMfenceLatency", &m_totalMfenceLatency);

   m_cpiBase = SubsecondTime::Zero();
   m_cpiBranchPredictor = SubsecondTime::Zero();
   m_cpiSerialization = SubsecondTime::Zero();
   m_cpiALURSFull = SubsecondTime::Zero();
   m_cpiFPURSFull = SubsecondTime::Zero();
   m_cpiLSURSFull = SubsecondTime::Zero();
   m_cpiVECRSFull = SubsecondTime::Zero();
   m_cpiSPhyRegFull = SubsecondTime::Zero();
   m_cpiVPhyRegFull = SubsecondTime::Zero();

   m_cpiLDQFull  = SubsecondTime::Zero();
   m_cpiSTQFull  = SubsecondTime::Zero();
   m_cpiVLDQFull = SubsecondTime::Zero();
   m_cpiVSTQFull = SubsecondTime::Zero();

   registerStatsMetric("rob_timer", core->getId(), "cpiBase", &m_cpiBase);
   registerStatsMetric("rob_timer", core->getId(), "cpiBranchPredictor", &m_cpiBranchPredictor);
   registerStatsMetric("rob_timer", core->getId(), "cpiSerialization", &m_cpiSerialization);
   registerStatsMetric("rob_timer", core->getId(), "cpiALURSFull", &m_cpiALURSFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiFPURSFull", &m_cpiFPURSFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiLSURSFull", &m_cpiLSURSFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiVECRSFull", &m_cpiVECRSFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiSPhyRegFull", &m_cpiSPhyRegFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiVPhyRegFull", &m_cpiVPhyRegFull);

   registerStatsMetric("rob_timer", core->getId(), "cpiLDQFull",  &m_cpiLDQFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiSTQFull",  &m_cpiSTQFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiVLDQFull", &m_cpiVLDQFull);
   registerStatsMetric("rob_timer", core->getId(), "cpiVSTQFull", &m_cpiVSTQFull);

   // Issue Queueの最大数
   m_statsALURSMax = 0;
   m_statsFPURSMax = 0;
   m_statsLSURSMax = 0;
   m_statsVECRSMax = 0;
   registerStatsMetric("rob_timer", core->getId(), "statsALURSMax", &m_statsALURSMax);
   registerStatsMetric("rob_timer", core->getId(), "statsFPURSMax", &m_statsFPURSMax);
   registerStatsMetric("rob_timer", core->getId(), "statsLSURSMax", &m_statsLSURSMax);
   registerStatsMetric("rob_timer", core->getId(), "statsVECRSMax", &m_statsVECRSMax);

   m_intRegisterFull    = 0;
   m_floatRegisterFull  = 0;
   m_vectorRegisterFull = 0;

   registerStatsMetric("rob_timer", core->getId(), "intRegisterFull",    &m_intRegisterFull);
   registerStatsMetric("rob_timer", core->getId(), "floatRegisterFull",  &m_floatRegisterFull);
   registerStatsMetric("rob_timer", core->getId(), "vectorRegisterFull", &m_vectorRegisterFull);

   m_cpiInstructionCache.resize(HitWhere::NUM_HITWHERES, SubsecondTime::Zero());
   for (int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++)
   {
      if (HitWhereIsValid((HitWhere::where_t)h))
      {
         String name = "cpiInstructionCache" + String(HitWhereString((HitWhere::where_t)h));
         registerStatsMetric("rob_timer", core->getId(), name, &(m_cpiInstructionCache[h]));
      }
   }
   m_cpiDataCache.resize(HitWhere::NUM_HITWHERES, SubsecondTime::Zero());
   for (int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++)
   {
      if (HitWhereIsValid((HitWhere::where_t)h))
      {
         String name = "cpiDataCache" + String(HitWhereString((HitWhere::where_t)h));
         registerStatsMetric("rob_timer", core->getId(), name, &(m_cpiDataCache[h]));
      }
   }

   for (size_t i = 0; i < frontstall_t::FrontStall_Max; i++){
      m_frontstall[i] = SubsecondTime::Zero();
      String name = "frontStall" + FrontStallString(frontstall_t(i));
      registerStatsMetric("rob_timer", core->getId(), name, &(m_frontstall[i]));
   }

   m_outstandingLongLatencyCycles = SubsecondTime::Zero();
   m_outstandingLongLatencyInsns = SubsecondTime::Zero();
   m_lastAccountedMemoryCycle = SubsecondTime::Zero();

   registerStatsMetric("rob_timer", core->getId(), "outstandingLongLatencyInsns", &m_outstandingLongLatencyInsns);
   registerStatsMetric("rob_timer", core->getId(), "outstandingLongLatencyCycles", &m_outstandingLongLatencyCycles);

   m_loads_count = 0;
   m_loads_latency = SubsecondTime::Zero();
   m_stores_count = 0;
   m_stores_latency = SubsecondTime::Zero();

   registerStatsMetric("rob_timer", core->getId(), "loads-count", &m_loads_count);
   registerStatsMetric("rob_timer", core->getId(), "loads-latency", &m_loads_latency);
   registerStatsMetric("rob_timer", core->getId(), "stores-count", &m_stores_count);
   registerStatsMetric("rob_timer", core->getId(), "stores-latency", &m_stores_latency);

   m_mem_disambig_hazard_count = 0;
   m_mem_disambig_hazard_vec_count = 0;
   m_mem_disambig_hazard_cycles_gain = SubsecondTime::Zero();
   registerStatsMetric("rob_timer", core->getId(), "mem-disambig-hazard-count", &m_mem_disambig_hazard_count);
   registerStatsMetric("rob_timer", core->getId(), "mem-disambig-hazard-vec-count", &m_mem_disambig_hazard_vec_count);
   registerStatsMetric("rob_timer", core->getId(), "mem-disambig-hazard-cycles-gain", &m_mem_disambig_hazard_cycles_gain);

   m_totalProducerInsDistance = 0;
   m_totalConsumers = 0;
   m_producerInsDistance.resize(windowSize, 0);

   registerStatsMetric("rob_timer", core->getId(), "totalProducerInsDistance", &m_totalProducerInsDistance);
   registerStatsMetric("rob_timer", core->getId(), "totalConsumers", &m_totalConsumers);
   for (unsigned int i = 0; i < m_producerInsDistance.size(); i++)
   {
      String name = "producerInsDistance[" + itostr(i) + "]";
      registerStatsMetric("rob_timer", core->getId(), name, &(m_producerInsDistance[i]));
   }

   if (m_mlp_histogram)
   {
      m_outstandingLoads.resize(HitWhere::NUM_HITWHERES);
      for (unsigned int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++)
      {
         if (HitWhereIsValid((HitWhere::where_t)h))
         {
            m_outstandingLoads[h].resize(MAX_OUTSTANDING, SubsecondTime::Zero());
            for(unsigned int i = 0; i < MAX_OUTSTANDING; ++i)
            {
               String name = String("outstandingLoads.") + HitWhereString((HitWhere::where_t)h) + "[" + itostr(i) + "]";
               registerStatsMetric("rob_timer", core->getId(), name, &(m_outstandingLoads[h][i]));
            }
         }
      }

      m_outstandingLoadsAll.resize(MAX_OUTSTANDING, SubsecondTime::Zero());
      for(unsigned int i = 0; i < MAX_OUTSTANDING; ++i)
      {
         String name = String("outstandingLoadsAll") + "[" + itostr(i) + "]";
         registerStatsMetric("rob_timer", core->getId(), name, &(m_outstandingLoadsAll[i]));
      }
   }

   registerStatsMetric("rob_timer", core->getId(), "VtoS_RdRequests", &m_VtoS_RdRequests);
   registerStatsMetric("rob_timer", core->getId(), "VtoS_WrRequests", &m_VtoS_WrRequests);

   m_VtoS_RdRequests = 0;
   m_VtoS_WrRequests = 0;

   Sim()->getHooksManager()->registerHook(HookType::HOOK_ROI_BEGIN, RobTimer::hookRoiBegin, (UInt64)this);
   Sim()->getHooksManager()->registerHook(HookType::HOOK_ROI_END, RobTimer::hookRoiEnd, (UInt64)this);
   Sim()->getHooksManager()->registerHook(HookType::HOOK_MAGIC_USER, RobTimer::hookSetVL, (UInt64)this);
   m_last_kanata_time = SubsecondTime::Zero();
   m_kanata_generated_in_this_region = false;

   UInt64 alu_window_size = Sim()->getCfg()->getIntArray("perf_model/core/interval_timer/alu_window_size", core->getId());
   m_alu_window_size = (alu_window_size == 0) ? UINT64_MAX : alu_window_size;
   UInt64 lsu_window_size = Sim()->getCfg()->getIntArray("perf_model/core/interval_timer/lsu_window_size", core->getId());
   m_lsu_window_size = (lsu_window_size == 0) ? UINT64_MAX : lsu_window_size;
   UInt64 fpu_window_size = Sim()->getCfg()->getIntArray("perf_model/core/interval_timer/fpu_window_size", core->getId());
   m_fpu_window_size = (fpu_window_size == 0) ? UINT64_MAX : fpu_window_size;
   UInt64 vec_window_size = Sim()->getCfg()->getIntArray("perf_model/core/interval_timer/vec_window_size", core->getId());
   m_vec_window_size = (vec_window_size == 0) ? UINT64_MAX : vec_window_size;

   m_alu_num_in_rs = 0;
   m_lsu_num_in_rs = 0;
   m_fpu_num_in_rs = 0;
   m_vec_num_in_rs = 0;

   m_latest_vecmem_commit_time = SubsecondTime::Zero();

   registerStatsMetric("rob_timer", core->getId(), "vec-ooo-issue",    &vec_ooo_issue_count);
   registerStatsMetric("rob_timer", core->getId(), "scalar-ooo-issue", &scalar_ooo_issue_count);
   registerStatsMetric("rob_timer", core->getId(), "vec_inorder_lost_ooo", &m_vec_inorder_lost_ooo);  // (2026-07-11) ready だが in-order で潰された vec 命令数(命令単位)
   registerStatsMetric("rob_timer", core->getId(), "lost_ooo_free_slot", &m_lost_ooo_free_slot);  // (2026-07-16) lost-OoO かつ issue スロット空き(バブル)
   registerStatsMetric("rob_timer", core->getId(), "lost_ooo_full_slot", &m_lost_ooo_full_slot);  // (2026-07-16) lost-OoO だが issue スロット飽和
   registerStatsMetric("rob_timer", core->getId(), "vld_gap_le2", &m_vld_gap_le2);
   registerStatsMetric("rob_timer", core->getId(), "vld_gap_3to8", &m_vld_gap_3to8);
   registerStatsMetric("rob_timer", core->getId(), "vld_gap_9to20", &m_vld_gap_9to20);
   registerStatsMetric("rob_timer", core->getId(), "vld_gap_21to50", &m_vld_gap_21to50);
   registerStatsMetric("rob_timer", core->getId(), "vld_gap_gt50", &m_vld_gap_gt50);
   registerStatsMetric("rob_timer", core->getId(), "dino_ooo_adds", &m_dino_ooo_adds);
   registerStatsMetric("rob_timer", core->getId(), "util_vecmem_busy_total", &m_vecmem_busy_total);
   registerStatsMetric("rob_timer", core->getId(), "util_vecarith_busy_total", &m_vecarith_busy_total);
   registerStatsMetric("rob_timer", core->getId(), "util_gate_checks", &m_dbg_ps_tot);
   registerStatsMetric("rob_timer", core->getId(), "util_gate_saturated", &m_dbg_ps_sat);
   registerStatsMetric("rob_timer", core->getId(), "util_max_mem_pct", &m_dbg_max_mem_util);
   registerStatsMetric("rob_timer", core->getId(), "util_max_arith_pct", &m_dbg_max_arith_util);
   // (2026-07-20) selective-inorder PC 表の容量十分性を測る。evictions が多い = 表が小さすぎる。
   //   evict_armed = taint 到達済みのまま追い出された数 = 学習の取りこぼし(性能への直接影響)。
   registerStatsMetric("rob_timer", core->getId(), "dino_table_adds", &m_dino_table_adds);
   registerStatsMetric("rob_timer", core->getId(), "dino_table_evictions", &m_dino_table_evictions);
   registerStatsMetric("rob_timer", core->getId(), "dino_table_evict_armed", &m_dino_table_evict_armed);

   registerStatsMetric("rob_timer", core->getId(), "inst-vec-reserve-count",    &m_inst_vec_reserve_count);

   registerStatsMetric("rob_timer", core->getId(), "vec-vec-ooo-issue",       &vector_overtake_vector_issue_count);
   registerStatsMetric("rob_timer", core->getId(), "scalar-vec-ooo-issue",    &scalar_overtake_vector_issue_count);
   registerStatsMetric("rob_timer", core->getId(), "vec-scalar-ooo-issue",    &vector_overtake_scalar_issue_count);
   registerStatsMetric("rob_timer", core->getId(), "scalar-scalar-ooo-issue", &scalar_overtake_scalar_issue_count);

   vector_overtake_vector_issue_count = 0;
   scalar_overtake_vector_issue_count = 0;
   vector_overtake_scalar_issue_count = 0;
   scalar_overtake_scalar_issue_count = 0;

   assert((m_ooo_check_region != 0) && !(m_ooo_check_region & (m_ooo_check_region - 1)));
   registerStatsMetric("rob_timer", core->getId(), "ooo_reorder_count", &m_ooo_region_count);

   m_last_lpiq_sequencenumber = 0;

   registerStatsMetric("rob_timer", core->getId(), "phyreg_late_bind_flush_count"    , &m_late_bind_flush_count);
   registerStatsMetric("rob_timer", core->getId(), "phyreg_full_dispatch_stall_count", &m_full_dispatch_stall_count);
   m_late_bind_flush_count = 0;
   m_full_dispatch_stall_count = 0;

   registerStatsMetric("rob_timer", core->getId(), "lpiq_inserted", &m_lpiq_inserted);
   registerStatsMetric("rob_timer", core->getId(), "lpiq_overflow", &m_lpiq_overflow);
   m_lpiq_inserted = 0;
   m_lpiq_overflow = 0;

   registerStatsMetric("rob_timer", core->getId(), "num_vecload", &m_num_vecload);
   registerStatsMetric("rob_timer", core->getId(), "num_vecload_l1d_hit", &m_num_vecload_hit);
   registerStatsMetric("rob_timer", core->getId(), "num_vecload_reserve", &m_num_vecload_reserve);
   registerStatsMetric("rob_timer", core->getId(), "num_vecload_reserve_hit", &m_num_vecload_reserve_hit);
   registerStatsMetric("rob_timer", core->getId(), "num_vldq_alloc", &m_num_vldq_alloc);
   // (2026-10-30 #95) VLDQ の利用内訳とマージ機会
   m_vldq_capacity = vec_load_queue;
   registerStatsMetric("rob_timer", core->getId(), "vldq_vl_insn", &m_vldq_vl_insn);
   registerStatsMetric("rob_timer", core->getId(), "vldq_vl_ordered", &m_vldq_vl_ordered);
   {
      const char *kn[3] = {"ld", "st", "ar"}, *cn[3] = {"reo", "ord", "nod"};
      for (int k = 0; k < 3; ++k)
         for (int s = 0; s < 3; ++s)
            registerStatsMetric("rob_timer", core->getId(), String("vcls_") + kn[k] + "_" + cn[s], &m_vcls[k][s]);
      registerStatsMetric("rob_timer", core->getId(), "vcls_vset", &m_vcls_vset);
      for (int k = 0; k < 3; ++k)
         for (int s = 0; s < 3; ++s) {
            String n = String(kn[k]) + "_" + cn[s];
            registerStatsMetric("rob_timer", core->getId(), "vovt_iss_" + n, &m_vovt_iss[k][s]);
            registerStatsMetric("rob_timer", core->getId(), "vovt_v_" + n, &m_vovt_v[k][s]);
            registerStatsMetric("rob_timer", core->getId(), "vovt_any_" + n, &m_vovt_any[k][s]);
         }
      const char *in[3] = {"reo", "ord", "all"};
      for (int s = 0; s < 3; ++s) {
         registerStatsMetric("rob_timer", core->getId(), String("vinf_sum_") + in[s], &m_vinf_sum[s]);
         registerStatsMetric("rob_timer", core->getId(), String("vinf_max_") + in[s], &m_vinf_max[s]);
      }
      registerStatsMetric("rob_timer", core->getId(), "vinf_cycles", &m_vinf_cycles);
      m_cfg_ordered_strict = Sim()->getCfg()->hasKey("perf_model/core/rob_timer/ordered_strict")
                             ? (int)Sim()->getCfg()->getInt("perf_model/core/rob_timer/ordered_strict") : 0;
      const char *on[2] = {"vd", "st"};
      for (int t = 0; t < 2; ++t) {
         registerStatsMetric("rob_timer", core->getId(), String("oovt_iss_") + on[t], &m_oovt_iss[t]);
         registerStatsMetric("rob_timer", core->getId(), String("oovt_v_") + on[t], &m_oovt_v[t]);
         registerStatsMetric("rob_timer", core->getId(), String("oovt_any_") + on[t], &m_oovt_any[t]);
         registerStatsMetric("rob_timer", core->getId(), String("oovt_vld_") + on[t], &m_oovt_vld[t]);
      }
      registerStatsMetric("rob_timer", core->getId(), "oovt_war_vd", &m_oovt_war);
      m_cfg_ordered_war_rename = Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/ordered_war_rename", false);
      registerStatsMetric("rob_timer", core->getId(), "war_rename_count", &m_war_rename_count);
      for (int i = 0; i < 17; ++i)
         registerStatsMetric("rob_timer", core->getId(), String("vinf_hist_reo_") + itostr(i), &m_vinf_hist[i]);
   }
   registerStatsMetric("rob_timer", core->getId(), "vldq_alloc_unit", &m_vldq_alloc_unit);
   registerStatsMetric("rob_timer", core->getId(), "vldq_alloc_strided", &m_vldq_alloc_strided);
   registerStatsMetric("rob_timer", core->getId(), "vldq_alloc_indexed", &m_vldq_alloc_indexed);
   registerStatsMetric("rob_timer", core->getId(), "vldq_alloc_other", &m_vldq_alloc_other);
   registerStatsMetric("rob_timer", core->getId(), "vldq_pair_live_nostore", &m_vldq_pair_live_nostore);
   registerStatsMetric("rob_timer", core->getId(), "vldq_pair_live_store", &m_vldq_pair_live_store);
   registerStatsMetric("rob_timer", core->getId(), "vldq_pair_dead", &m_vldq_pair_dead);
   registerStatsMetric("rob_timer", core->getId(), "vldq_pair_unit_adj", &m_vldq_pair_unit_adj);
   registerStatsMetric("rob_timer", core->getId(), "vldq_pair_unit_adj_nostore", &m_vldq_pair_unit_adj_nostore);
   registerStatsMetric("rob_timer", core->getId(), "vldq_occ_sum", &m_vldq_occ_sum);
   registerStatsMetric("rob_timer", core->getId(), "vldq_occ_max", &m_vldq_occ_max);
   registerStatsMetric("rob_timer", core->getId(), "num_vecinst", &m_num_vecinst);
   registerStatsMetric("rob_timer", core->getId(), "num_vecinst_reserve", &m_num_vecinst_reserve);
   // consume-based clear 内部統計 (2026-06-17)
   registerStatsMetric("rob_timer", core->getId(), "regflow_consume_marks", &registerDependencies->stat_consume_marks);
   registerStatsMetric("rob_timer", core->getId(), "regflow_branch_pclear", &registerDependencies->stat_branch_pclear);
   registerStatsMetric("rob_timer", core->getId(), "regflow_idle_clear",    &registerDependencies->stat_idle_clear);
   registerStatsMetric("rob_timer", core->getId(), "regflow_regs_freed",    &registerDependencies->stat_regs_freed);
   registerStatsMetric("rob_timer", core->getId(), "regflow_clear_events",  &registerDependencies->stat_clear_events);
   registerStatsMetric("rob_timer", core->getId(), "regflow_branches",      &registerDependencies->stat_branches);
   registerStatsMetric("rob_timer", core->getId(), "regflow_live_sum",      &registerDependencies->stat_live_sum);
   registerStatsMetric("rob_timer", core->getId(), "regflow_live_max",      &registerDependencies->stat_live_max);
   registerStatsMetric("rob_timer", core->getId(), "regflow_life_sum",      &registerDependencies->stat_life_sum);
   registerStatsMetric("rob_timer", core->getId(), "regflow_life_max",      &registerDependencies->stat_life_max);
   registerStatsMetric("rob_timer", core->getId(), "regflow_life_count",    &registerDependencies->stat_life_count);

   registerStatsMetric ("rob_timer", core->getId(), "preload_count", &m_preload_count);
   m_preload_count = 0;

   m_lowpri_inst_find_mode = false;

   m_mem_stats = new MemStatsManager(&now, &enable_rob_timer_log, &rob_start_cycle);
   // (2026-07-12) 飽和カウンタの公平/不公平ゲート:
   //   既定(下記を呼ばない)= 対称/公平 (miss+1 / hit-1 / 範囲±4 / 閾値2, クロスオーバー miss率 50%)。
   //   default_inorder 時のみ、非対称/不公平カウンタを注入する。ヒット優勢でもメモリバウンドな
   //   gather(例 cc_kron: L1 65%hit だが DRAM ミスが AMAT の 87%)をトリガ化するのが狙い。
   //   既定 miss+4 / hit-1 / 範囲±8 → クロスオーバー miss率 r*=hit/(miss+hit)=1/5=20%。config で調整可。
   if (m_cfg_default_inorder) {
      // config API に getIntDefault は無いので hasKey ? getInt : default で読む(既存 trigger_table_size と同流儀)。
      auto _cfgIntDef = [](const char *key, int dflt) -> int {
         return Sim()->getCfg()->hasKey(key) ? (int)Sim()->getCfg()->getInt(key) : dflt;
      };
      int ms = _cfgIntDef("perf_model/core/rob_timer/saturation_counter_miss_step", 4);
      int hs = _cfgIntDef("perf_model/core/rob_timer/saturation_counter_hit_step", 1);
      int rg = _cfgIntDef("perf_model/core/rob_timer/saturation_counter_range", 8);
      int th = _cfgIntDef("perf_model/core/rob_timer/saturation_counter_threshold", 2);
      m_mem_stats->setCounterParams(ms, hs, rg, th);
   } else if (Sim()->getCfg()->hasKey("perf_model/core/rob_timer/reserveflow_sat_range")) {
      // (2026-07-13) RFLOW でも counter range を拡張(対称 miss+1/hit-1 は維持、閾値2)。
      //   removal 側ヒステリシス(reserveflow_hit_removal_threshold)を ±4 より深く振るために counter の
      //   飽和端を広げる。bimodal load(pr_web 0x15b94)を「定着した trigger は容易に削除しない」化する実験。
      int rg = (int)Sim()->getCfg()->getInt("perf_model/core/rob_timer/reserveflow_sat_range");
      m_mem_stats->setCounterParams(1, 1, rg, (int)m_MISS_RATE_THRESHOLD);
   }

   m_reg_manager = new RegisterManager (core->getId(), m_vec_reserve_policy);
   // if (isUseNonpriVector (m_vec_reserve_policy)) {
   m_priority_manager = new PriorityManager (&now, m_vec_reserve_policy);
   // } else {
   //    m_priority_manager = NULL;
   // }

   m_vector_issue_tracer = new VectorIssueTracer();
}

void RobTimer::logMemAccessFootprintCsv(const DynamicMicroOp &uop, UInt64 address)
{
   if (!m_mem_access_heatmap) {
      return;
   }

   const MicroOp *microop = uop.getMicroOp();
   if (!microop->isLoad() && !microop->isStore()) {
      return;
   }

   const bool is_gather_scatter = microop->isVecMem() && !microop->canVecSquash();
   const char *type = is_gather_scatter ? (microop->isLoad() ? "GA" : "SC")
                                        : (microop->isLoad() ? "LD" : "ST");

   UInt64 insn_id = uop.getInstructionSequenceNumber();
   UInt64 size = microop->getMemoryAccessSize();
   if (microop->isVector() && !is_gather_scatter) {
      size *= (uop.getNumMergedInst() + 1);
   }

   if (!m_mem_access_fp) {
      m_mem_access_fp = std::fopen("mem_access_footprint.csv", "w");
      if (!m_mem_access_fp) return;
   }

   if (!m_mem_access_header_written) {
      std::fseek(m_mem_access_fp, 0, SEEK_END);
      if (std::ftell(m_mem_access_fp) == 0) {
         std::fprintf(m_mem_access_fp, "insn_id,addr,type,size\n");
      }
      m_mem_access_header_written = true;
   }

   std::fprintf(m_mem_access_fp, "%lu,0x%lx,%s,%lu\n", insn_id, address, type, size);
}

RobTimer::~RobTimer()
{
   if (m_vlife_fp) { pclose(m_vlife_fp); m_vlife_fp = nullptr; }
   for(Rob::iterator it = this->rob.begin(); it != this->rob.end(); ++it)
      it->free();

   {
      // (2026-07-22) trigger 登録の由来ダンプ(vluxei が⑤で登録され①のhit-removalで消えるかの確認)
      std::set<UInt64> pcs;
      for (auto&kv:m_dbg_add_by_miss) pcs.insert(kv.first);
      for (auto&kv:m_dbg_add_by_dino) pcs.insert(kv.first);
      for (auto&kv:m_dbg_hit_rm)      pcs.insert(kv.first);
      for (auto&kv:m_dbg_fire)       pcs.insert(kv.first);
      for (auto&kv:m_dbg_ignored)    pcs.insert(kv.first);
      if (FILE*fp=std::fopen("trigger_origin.csv","w")) {
         std::fprintf(fp,"pc,add_by_miss,add_by_dino,hit_rm,fire,ignored\n");
         for (UInt64 pc:pcs) {
            std::fprintf(fp,"0x%lx,%lu,%lu,%lu,%lu,%lu\n", pc,
               (unsigned long)(m_dbg_add_by_miss.count(pc)?m_dbg_add_by_miss[pc]:0),
               (unsigned long)(m_dbg_add_by_dino.count(pc)?m_dbg_add_by_dino[pc]:0),
               (unsigned long)(m_dbg_hit_rm.count(pc)?m_dbg_hit_rm[pc]:0),
               (unsigned long)(m_dbg_fire.count(pc)?m_dbg_fire[pc]:0),
               (unsigned long)(m_dbg_ignored.count(pc)?m_dbg_ignored[pc]:0));
         }
         std::fclose(fp);
      }
   }
   if (m_mem_access_fp) {
      std::fclose(m_mem_access_fp);
      m_mem_access_fp = NULL;
   }

   // (2026-07-19) selective-inorder 診断ダンプ: 全 vec load PC の counter / big_gap率 / taint 数 / disasm。

   // (2026-07-16) pipe-gap 解析ダンプ: tainted 化したロード PC と、その結果 OoO 発行した命令 PC を

   // [DISAMBIG-HAZARD] dump per-(load_pc, store_pc) hazard counts to CSV.
   if (!m_disambig_hazard_map.empty()) {
      FILE *fp = std::fopen("mem_disambig_hazard.csv", "w");
      if (fp) {
         std::fprintf(fp, "load_pc,store_pc,count,cycles_gain_fs,is_vector,sample_addr\n");
         std::vector<std::pair<std::pair<uint64_t,uint64_t>, DisambigHazardEntry>> v(
            m_disambig_hazard_map.begin(), m_disambig_hazard_map.end());
         std::sort(v.begin(), v.end(),
                   [](const auto &a, const auto &b){ return a.second.count > b.second.count; });
         for (auto &kv : v) {
            std::fprintf(fp, "0x%lx,0x%lx,%lu,%lu,%d,0x%lx\n",
                         kv.first.first, kv.first.second,
                         kv.second.count, kv.second.cycles_gain.getFS(),
                         kv.second.is_vector ? 1 : 0,
                         kv.second.sample_addr);
         }
         std::fclose(fp);
      }
   }

   // W-FIFOを使用した命令の頻度順でソートして出力する
   std::vector<std::pair<UInt64, std::pair<UInt64, String>>> v;
   for (auto it = m_lpiq_stats.begin(); it != m_lpiq_stats.end(); it++) {
      // (count, (PC, assembly))
      v.push_back(std::make_pair((it->second).first,
                                 std::make_pair(it->first, (it->second).second)));
   }
   std::sort(v.begin(), v.end());
   // Counting up all LPIQ usage:
   UInt64 lpiq_total = 0;
   for (auto it = v.begin(); it != v.end(); it++) { lpiq_total += it->first; }
   std::cout << "-----------\n";
   std::cout << "LPIQ usage (" << std::dec << lpiq_total << ")\n";
   std::cout << "-----------\n";
   for (auto it = v.begin(); it != v.end(); it++) {
      std::cout << std::hex << (it->second).first << ", " << std::dec << it->first << " : " << (it->second).second << '\n';
   }

   // (2026-07-11) Trigger Table (ReserveFlow) の最終状態をダンプする。
   //   cout に人間可読サマリ + 各エントリ、加えて trigger_table.csv に機械可読で出力
   //   (disambig CSV と同流儀 = rerun.sh の cp で各 sim dir に残る)。
   std::cout << "-------------------\n";
   std::cout << "Trigger Table (ReserveFlow) final state\n";
   std::cout << "-------------------\n";
   std::cout << "size=" << std::dec << m_regflow_ino_trigger_table.size()
             << " max=" << m_trigger_table_size
             << " adds=" << m_trigger_table_adds
             << " evictions=" << m_trigger_table_evictions
             << " recency_reset=" << m_trigger_recency_reset
             << " ignore_set=" << m_trigger_ignore_set
             << " decay_ticks=" << m_trigger_recency_decay_ticks
             << " backedge_recency_clears=" << m_trigger_backedge_recency_clears << "\n";
   {
      int _tt_i = 0;
      for (auto it = m_regflow_ino_trigger_table.begin(); it != m_regflow_ino_trigger_table.end(); ++it, ++_tt_i) {
         std::cout << "TT[" << std::dec << _tt_i << "] PC=0x" << std::hex << it->pc << std::dec
                   << " ignore=" << (int)it->ignore
                   << " recency=" << (int)it->recency << "\n";
      }
      FILE *tt_fp = std::fopen("trigger_table.csv", "w");
      if (tt_fp) {
         std::fprintf(tt_fp, "idx,pc,ignore,recency\n");
         _tt_i = 0;
         for (auto it = m_regflow_ino_trigger_table.begin(); it != m_regflow_ino_trigger_table.end(); ++it, ++_tt_i) {
            std::fprintf(tt_fp, "%d,0x%lx,%d,%d\n",
                         _tt_i, (unsigned long)it->pc, (int)it->ignore, (int)it->recency);
         }
         std::fclose(tt_fp);
      }
   }

   // Vector Dcache Stats を出力する
   std::cout << "-------------------\n";
   std::cout << "Vector DCache usage\n";
   std::cout << "-------------------\n";
   for (int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++) {
      String name = String(HitWhereString((HitWhere::where_t)h));
      std::cout << name << ", ";
   }
   std::cout << '\n';
   for (auto it = m_vec_dcache_stats.begin(); it != m_vec_dcache_stats.end(); it++) {
      // Calculate L1/L2 hit rate
      UInt64 hit_count = 0, whole_count = 0;
      for (int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++) {
         whole_count += (it->second)->hitwhere[h];
         if (h != HitWhere::DRAM) {
            hit_count += (it->second)->hitwhere[h];
         }
      }
      if (whole_count < 100) {
         continue;
      }
      std::cout << std::hex << it->first << ", ";
      std::cout << std::fixed << std::setprecision(3) << (static_cast<double>(hit_count)/whole_count) << ", ";

      for (int h = HitWhere::WHERE_FIRST ; h < HitWhere::NUM_HITWHERES ; h++) {
         std::cout << std::dec << (it->second)->hitwhere[h] << ", ";
      }
      std::cout << " : " << (it->second)->assembly << '\n';
   }

   // std::cout << "-------------------\n";
   // std::cout << "Preload usage\n";
   // std::cout << "-------------------\n";
   // for (auto it = m_preload_stats.begin(); it != m_preload_stats.end(); it++) {
   //    std::cout << std::hex << it->first << ", " << std::dec << (it->second).first << " : " << (it->second).second << '\n';
   // }

   generateVectorStats();

   // ベクトル命令の発行パターンを分析してGraphviz形式で出力
   if (m_enable_vector_trace && m_vector_issue_tracer) {
      m_vector_issue_tracer->analyzeIssuePatterns();
      m_vector_issue_tracer->generateIssuePatternGraphviz("vector_issue_patterns.dot");
   }

   delete m_mem_stats;
   delete m_reg_manager;
   delete m_priority_manager;
   delete m_vector_issue_tracer;
}

void RobTimer::generateVectorStats ()
{
   // 例：m_vec_stats_listは以下のような型のコンテナと仮定する
   // std::vector<std::tuple<unsigned long, PriorityManager::inst_priority_t, int, int, int, int, std::string>> m_vec_stats_list;

   // 集計用の構造体（各優先度ごと）
   struct PriorityAggregated {
      int total_cycles = 0;
      int inst_count = 0;
      int total_lpiq_cycles = 0;
      int lpiq_count = 0;
      std::string comments;
   };

   // 各PCごとの集計情報
   struct PCAggregated {
      unsigned long pc;
      int total_inst_count = 0; // このPCの全優先度の命令数の合計（ソート用）
      // 出力順は：0 = High, 1 = Normal, 2 = Reserve
      PriorityAggregated prio[3];
   };

   //  std::vector<std::tuple<unsigned long, PriorityManager::inst_priority_t, int, int, int, int, std::string>> m_vec_stats_list;
   // ※ここに m_vec_stats_list のデータが入っていると仮定

   // PCごとの集計用マップ
   std::map<unsigned long, PCAggregated> aggregated;

   // 各レコードをPCで集計
   for (auto& entry : m_vec_stats_list) {
      unsigned long pc         = std::get<0>(entry);
      PriorityManager::inst_priority_t prio_enum = std::get<1>(entry);
      int cycles               = std::get<2>(entry);
      int count                = std::get<3>(entry);
      int lpiq_cycles          = std::get<4>(entry);
      int lpiq_count           = std::get<5>(entry);
      const auto &comment      = std::get<6>(entry);
      // 優先度を出力順に合わせる：High→Normal→Reserve

      int index;
      if (prio_enum == PriorityManager::inst_priority_t::High)
          index = 0;
      else if (prio_enum == PriorityManager::inst_priority_t::Reserve)
          index = 2;
      else
          index = 1; // Normal（それ以外の場合）

      if (aggregated.find(pc) == aggregated.end()) {
         PCAggregated agg;
         agg.pc = pc;
         aggregated[pc] = agg;
      }
      aggregated[pc].total_inst_count += count;
      PriorityAggregated &pagg = aggregated[pc].prio[index];
      pagg.total_cycles       += cycles;
      pagg.inst_count         += count;
      pagg.total_lpiq_cycles  += lpiq_cycles;
      pagg.lpiq_count         += lpiq_count;
      if (!comment.empty()) {
         if (!pagg.comments.empty())
            pagg.comments += " | ";
         pagg.comments += comment.c_str();
      }
   }

   // マップをvectorに移して、命令出現頻度（命令数合計）順にソート（降順）
   std::vector<PCAggregated> sorted;
   for (auto &pair : aggregated) {
       sorted.push_back(pair.second);
   }
   std::sort(sorted.begin(), sorted.end(), [](const PCAggregated &a, const PCAggregated &b) {
       return a.total_inst_count > b.total_inst_count;
   });

   // ヘッダ出力
   std::cout << "------------------------------------------------------------\n";
   std::cout << "Aggregated Vector Instruction Statistics\n";
   std::cout << "------------------------------------------------------------\n";

   // 各PCについて出力
   // 各ブロックは固定フォーマットで出力し、各優先度ごとの情報がなるべく同じ位置に揃うようにする
   const char* prio_names[3] = {"High   ", "Normal ", "Reserve"};
   for (auto &entry : sorted) {
      // 各優先度ごとに出力（固定のカラム幅）
      for (int i = 0; i < 3; i++) {
         PriorityAggregated &p = entry.prio[i];
         if (p.inst_count > 0) {
            double avg = static_cast<double>(p.total_cycles) / p.inst_count;
            if (p.lpiq_count != 0) {
                double lpiq_avg = static_cast<double>(p.total_lpiq_cycles) / p.lpiq_count;
                fprintf(stderr, "PC=%08lx | %s: %10d, avg = %7.2lf, %10d, lpiq_avg = %7.2lf, %s\n",
                        entry.pc, prio_names[i], p.inst_count, avg, p.lpiq_count, lpiq_avg, p.comments.c_str());
            } else {
                fprintf(stderr, "PC=%08lx | %s: %10d, avg = %7.2lf, %10s, lpiq_avg = %7s, %s\n",
                        entry.pc, prio_names[i], p.inst_count, avg, "", "", p.comments.c_str());
            }
         }
      }
   }
}

void RobTimer::RobEntry::init(DynamicMicroOp *_uop, UInt64 sequenceNumber)
{
   ready = SubsecondTime::MaxTime();
   readyMax = SubsecondTime::Zero();
   regReadyMax = SubsecondTime::Zero();
   memReadyMax = SubsecondTime::Zero();
   lastMemDepStorePc = 0;
   lastMemDepAddr = 0;
   addressReady = SubsecondTime::MaxTime();
   addressReadyMax = SubsecondTime::Zero();
   issued = SubsecondTime::MaxTime();
   done = SubsecondTime::MaxTime();

   uop = _uop;
   uop->setSequenceNumber(sequenceNumber);

   addressProducers.clear();

   numInlineDependants = 0;
   vectorDependants = NULL;

   commitDependant = 0;

   kanata_registered = false;
   front_stall_now = false;
   lost_ooo_counted = false;
   tainted = false;
   vinf_cls = -1;
   war_renamed = false;
   vreg_alloc_done = false;
}

void RobTimer::RobEntry::free()
{
   delete uop;
   if (vectorDependants)
      delete vectorDependants;
}

void RobTimer::RobEntry::addDependant(RobTimer::RobEntry* dep)
{
   if (numInlineDependants < MAX_INLINE_DEPENDANTS)
   {
      inlineDependants[numInlineDependants++] = dep;
   }
   else
   {
      if (vectorDependants == NULL)
      {
         vectorDependants = new std::vector<RobEntry*>();
      }
      vectorDependants->push_back(dep);
   }
}

uint64_t RobTimer::RobEntry::getNumDependants() const
{
   return numInlineDependants + (vectorDependants ? vectorDependants->size() : 0);
}

RobTimer::RobEntry* RobTimer::RobEntry::getDependant(size_t idx) const
{
   if (idx < MAX_INLINE_DEPENDANTS)
   {
      LOG_ASSERT_ERROR(idx < numInlineDependants, "Invalid idx %d", idx);
      return inlineDependants[idx];
   }
   else
   {
      LOG_ASSERT_ERROR(idx - MAX_INLINE_DEPENDANTS < vectorDependants->size(), "Invalid idx %d", idx);
      return (*vectorDependants)[idx - MAX_INLINE_DEPENDANTS];
   }
}

RobTimer::RobEntry *RobTimer::findEntryBySequenceNumber(UInt64 sequenceNumber)
{
   // Assumption: MicroOps in the ROB are numbered sequentially, none of them are removed halfway
   UInt64 first = rob[0].uop->getSequenceNumber();
   UInt64 position = sequenceNumber - first;
   LOG_ASSERT_ERROR(position < rob.size(), "Sequence number %ld outside of ROB", sequenceNumber);
   RobEntry *entry = &rob[position];
   LOG_ASSERT_ERROR(entry->uop->getSequenceNumber() == sequenceNumber, "Sequence number %ld unexpectedly not at ROB position %ld", sequenceNumber, position);
   return entry;
}

boost::tuple<uint64_t,SubsecondTime> RobTimer::simulate(const std::vector<DynamicMicroOp*>& insts)
{
   uint64_t totalInsnExec = 0;
   SubsecondTime totalLat = SubsecondTime::Zero();


   UInt64 current_instruction_seqnum = INVALID_SEQNR;
   for (std::vector<DynamicMicroOp*>::const_iterator it = insts.begin(); it != insts.end(); it++ )
   {
      if ((*it)->isSquashed())
      {
         delete *it;
         continue;
      }

      RobEntry *entry = &this->rob.next();
      entry->init(*it, nextSequenceNumber++);

      if (entry->uop->isFirst()) {
         current_instruction_seqnum = entry->uop->getSequenceNumber();
      }
      entry->uop->setInstructionSequenceNumber(current_instruction_seqnum);

      // Add = calculate dependencies, add yourself to list of depenants
      // If no dependants in window: set ready = now()
      uint64_t lowestValidSequenceNumber = this->rob.size() > 0 ? this->rob.front().uop->getSequenceNumber() : 0;

      if (rob_debug_seqnumber != 0 && lowestValidSequenceNumber > 0)
      {
         if (entry->uop->getSequenceNumber() > rob_debug_seqnumber &&
             entry->uop->getSequenceNumber() < rob_debug_seqnumber + 100) {
            fprintf (stderr, "Debug SequenceNuber (%ld) enable.\n", entry->uop->getSequenceNumber());
            enable_rob_debug_seqnumber = true;
         } else {
            enable_rob_debug_seqnumber = false;
         }
      }

      if (entry->uop->getMicroOp()->isStore())
      {
         for(unsigned int i = 0; i < entry->uop->getMicroOp()->getAddressRegistersLength(); ++i)
         {
            dl::Decoder::decoder_reg reg = entry->uop->getMicroOp()->getAddressRegister(i);
            uint64_t addressProducer = this->registerDependencies->peekProducer(reg, lowestValidSequenceNumber);
            if (addressProducer != INVALID_SEQNR)
            {
               RobEntry *prodEntry = this->findEntryBySequenceNumber(addressProducer);
               if (prodEntry->done != SubsecondTime::MaxTime())
                  entry->addressReadyMax = std::max(entry->addressReadyMax, prodEntry->done);
               else
                  entry->addAddressProducer(addressProducer);
            }
         }
         if (entry->getNumAddressProducers() == 0)
            entry->addressReady = entry->addressReadyMax;
      }

      if (entry->uop->getMicroOp()->isVecMem()) { // Vector命令のためにAddressReadyを追加しておく
         for(unsigned int i = 0; i < entry->uop->getMicroOp()->getAddressRegistersLength(); ++i) {
            dl::Decoder::decoder_reg reg = entry->uop->getMicroOp()->getAddressRegister(i);
            uint64_t addressProducer = this->registerDependencies->peekProducer(reg, lowestValidSequenceNumber);
            if (addressProducer != INVALID_SEQNR) {
               RobEntry *prodEntry = this->findEntryBySequenceNumber(addressProducer);
               if (prodEntry->done != SubsecondTime::MaxTime())
                  entry->addressReadyMax = std::max(entry->addressReadyMax, prodEntry->done);
               else
                  entry->addAddressProducer(addressProducer);
            }
         }
         if (entry->getNumAddressProducers() == 0)
            entry->addressReady = entry->addressReadyMax;
      }

      this->registerDependencies->setDependencies(*entry->uop, lowestValidSequenceNumber);
      this->memoryDependencies->setDependencies(*entry->uop, lowestValidSequenceNumber,
                                                entry->uop->getInstructionSequenceNumber());
      this->vectorDependencies->setDependencies(*entry->uop);

      setVSETDependencies (*entry->uop, lowestValidSequenceNumber);

      manageInstructionReserve(entry); // 命令の予約を制御する

      if (m_vector_issue_tracer && m_enable_vector_trace) {
         m_vector_issue_tracer->traceVectorIssue(entry->uop, now.getCycleCount());
      }

      if (m_store_to_load_forwarding && entry->uop->getMicroOp()->isLoad() &&
          !entry->uop->getMicroOp()->isVector()) // In Vector, remove dependency for forwarding not support.
      {
         for(unsigned int i = 0; i < entry->uop->getDependenciesLength(); ++i)
         {
            uint64_t _fdep = entry->uop->getDependency(i);
            if (!(rob.size() && _fdep >= rob[0].uop->getSequenceNumber())) continue;  // producer retire 済=forward 元なし
            RobEntry *prodEntry = this->findEntryBySequenceNumber(_fdep);
            // If we depend on a store
            if (prodEntry->uop->getMicroOp()->isStore() &&
                !prodEntry->uop->getMicroOp()->isVector())  // In Vector, remove dependency for forwarding not support.
            {
               // Remove dependency on the store (which won't execute until it reaches the front of the ROB)
               entry->uop->removeDependency(entry->uop->getDependency(i));

               // Add dependencies to the producers of the value being stored instead
               // Remark: one of these may be producing the store address, but because the store has to be
               //         disambiguated, it's correct to have the load depend on the address producers as well.
               for(unsigned int j = 0; j < prodEntry->uop->getDependenciesLength(); ++j) {
                 entry->uop->addDependency(prodEntry->uop->getDependency(j));
               }
               break;
            }
         }
      }

      // Add ourselves to the dependants list of the uops we depend on
      uint64_t minProducerDistance = UINT64_MAX;
      m_totalConsumers += 1 ;
      uint64_t deps_to_remove[128], num_dtr = 0;
      // [DISAMBIG-HAZARD] build a quick lookup set of memory-dep seqnrs so we
      // can split readyMax updates between register and memory dependencies.
      std::set<uint64_t> mem_dep_set;
      for (uint32_t mi = 0; mi < entry->uop->getNumMemoryDependencies(); ++mi)
         mem_dep_set.insert(entry->uop->getMemoryDependency(mi));
      for(unsigned int i = 0; i < entry->uop->getDependenciesLength(); ++i)
      {
         uint64_t _dep = entry->uop->getDependency(i);
         if (!(rob.size() && _dep >= rob[0].uop->getSequenceNumber())) {
            // producer 既に retire = 依存は満たされた(結果は過去に確定) → 依存リストから外す
            // readyMax は過去値=不変なので加算不要(retire 済 producer の done は既に反映済み)
            deps_to_remove[num_dtr++] = _dep;
            LOG_ASSERT_ERROR(num_dtr < 128, "dependency list exceeds 128");
            continue;
         }
         RobEntry *prodEntry = this->findEntryBySequenceNumber(_dep);
         minProducerDistance = std::min( minProducerDistance,  entry->uop->getSequenceNumber() - prodEntry->uop->getSequenceNumber() );
         const bool is_mem_dep = mem_dep_set.count(_dep) > 0;
         if (prodEntry->done != SubsecondTime::MaxTime())
         {
            // If producer is already done (but hasn't reached writeback stage), remove it from our dependency list
            deps_to_remove[num_dtr++] = _dep;
            entry->readyMax = std::max(entry->readyMax, prodEntry->done);
            if (is_mem_dep) {
               if (prodEntry->done > entry->memReadyMax) {
                  entry->memReadyMax = prodEntry->done;
                  entry->lastMemDepStorePc = prodEntry->uop->getMicroOp()->getInstruction()->getAddress();
                  entry->lastMemDepAddr = prodEntry->uop->getAddress().address;
               }
            } else {
               if (prodEntry->done > entry->regReadyMax) {
                  entry->regReadyMax = prodEntry->done;
                  // earliest-data-ready を伝播(ロードの非gated 最早データ ready 時刻)
               }
            }
            LOG_ASSERT_ERROR(num_dtr < 128, "dependency list exceeds 128");
         }
         else
         {
            prodEntry->addDependant(entry);
         }
      }

      // Make sure we are in the dependant list of all of our address producers
      for(unsigned int i = 0; i < entry->getNumAddressProducers(); ++i)
      {
        if (rob.size() && entry->getAddressProducer(i) >= rob[0].uop->getSequenceNumber())
        {
          RobEntry *prodEntry = this->findEntryBySequenceNumber(entry->getAddressProducer(i));
          bool found = false;
          for(unsigned int j = 0; j < prodEntry->getNumDependants(); ++j)
            if (prodEntry->getDependant(j) == entry)
            {
              found = true;
              break;
            }
          LOG_ASSERT_ERROR(found == true, "Store %ld depends on %ld for address production, but is not in its dependants list",
                           entry->uop->getSequenceNumber(), prodEntry->uop->getSequenceNumber());
        }
      }

      if (minProducerDistance != UINT64_MAX)
      {
         m_totalProducerInsDistance += minProducerDistance;
         // KENZO: not sure why the distance can be larger than the windowSize, but it happens...
         if (minProducerDistance >= m_producerInsDistance.size())
            minProducerDistance = m_producerInsDistance.size()-1;
         m_producerInsDistance[ minProducerDistance ]++ ;
      }
      else
      {
         // Not depending on any instruction in the rob
         m_producerInsDistance[ 0 ] += 1 ;
      }

      // If there are any dependencies to be removed, do this after iterating over them (don't mess with the list we're reading)
      LOG_ASSERT_ERROR(num_dtr < sizeof(deps_to_remove)/sizeof(deps_to_remove[0]), "Have to remove more dependencies than I expected");
      for(uint64_t i = 0; i < num_dtr; ++i)
         entry->uop->removeDependency(deps_to_remove[i]);
      if (entry->uop->getDependenciesLength() == 0)
      {
         // We have no dependencies in the ROB: mark ourselves as ready
         entry->ready = entry->readyMax;
      }

      // Backup initial dependencies (rollbacks when flush)
      entry->uop->backupInitialDependencies();

      if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         std::cout<<"** simulate: "<< entry->uop->getMicroOp()->toShortString(true) << std::endl << entry->uop->getMicroOp()->toString()<<std::endl;
      }

      if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         std::cout << "Type = " << (*it)->getMicroOp()->getSubtype() <<
             " count = " <<
             m_uop_type_count[(*it)->getMicroOp()->getSubtype()] << '\n';
      }

      m_uop_type_count[(*it)->getMicroOp()->getSubtype()]++;
      m_uops_total++;

      if ((*it)->isFirst()) {
         m_inst_type_count[(*it)->getMicroOp()->getSubtype()]++;
         m_inst_total++;
         // 計装(2026-07-05): 全ベクトル命令の in-order(Reserve)分類比率(命令単位, retire時)
         if ((*it)->getMicroOp()->isVector()) {
            m_num_vecinst++;
            if ((*it)->isReserveInst()) m_num_vecinst_reserve++;
         }
      }

      if ((*it)->getMicroOp()->isX87()) m_uops_x87++;
      if ((*it)->getMicroOp()->isPause()) m_uops_pause++;

      if (m_uops_total > 10000 && m_uops_x87 > m_uops_total / 20)
         LOG_PRINT_WARNING_ONCE("Significant fraction of x87 instructions encountered, accuracy will be low. Compile without -mno-sse2 -mno-sse3 to avoid.");

      m_priority_manager->countTargetInst(*(*it)->getMicroOp());
   }

   if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
#ifdef STOP_PERCYCLE
   char a;
   std::cin >> a;
#endif
   }

   while (true)
   {
      uint64_t instructionsExecuted;
      SubsecondTime latency;
      execute(instructionsExecuted, latency);
      totalInsnExec += instructionsExecuted;
      totalLat += latency;
      if (latency == SubsecondTime::Zero())
         break;
      if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
#ifdef STOP_PERCYCLE
          std::cin >> a;
#endif
      }

      // // Deadlock possibility check
      // if (m_last_committed_time.getCycleCount() == 0 ? false :
      //     now.getCycleCount() - m_last_committed_time.getCycleCount() >= 100000) {
      //    printRob (true, false);
      //    fprintf (stderr, "Execution DEADLOCKED?, now=%ld, last=%ld",
      //             now.getCycleCount(),
      //             m_last_committed_time.getCycleCount());
      //    exit (EXIT_FAILURE);
      // }

   }

   return boost::tuple<uint64_t,SubsecondTime>(totalInsnExec, totalLat);
}

void RobTimer::synchronize(SubsecondTime time)
{
   // NOTE: depending on how far we jumped ahead (usually a considerable amount),
   //       we may want to flush the ROB and reset other queues
   //printf("RobTimer::synchronize(%lu) %+ld\n", time, (int64_t)time-now);
   now.setElapsedTime(time);
}

SubsecondTime* RobTimer::findCpiComponent()
{
   // Determine the CPI component corresponding to the first non-committed instruction
   for(uint64_t i = 0; i < m_num_in_rob; ++i)
   {
      RobEntry *entry = &rob.at(i);
      DynamicMicroOp *uop = entry->uop;
      // Skip over completed instructions
      if (entry->done < now)
         continue;
      // This is the first instruction in the ROB which is still executing
      // Assume everyone is blocked on this one
      // Assign 100% of this cycle to this guy's CPI component
      if (uop->getMicroOp()->isSerializing() || uop->getMicroOp()->isMemBarrier())
         return &m_cpiSerialization;
      else if (uop->getMicroOp()->isLoad() || uop->getMicroOp()->isStore())
         return &m_cpiDataCache[uop->getDCacheHitWhere()];
      else
         return NULL;
   }
   // No instruction is currently executing
   return NULL;
}

// (2026-10-30 #95) VLDQ の利用内訳とマージ機会の計装 (Bloom VLDQ 時のみ呼ぶ。タイミングには影響しない)
void RobTimer::vldqStatsDispatch(DynamicMicroOp &uop, bool assigned)
{
   const MicroOp *mop = uop.getMicroOp();
   if (mop->isStore()) {   // ストア命令ごとに 1 回 (命令内の最初のストア uop で数える)
      if (uop.getInstructionSequenceNumber() != m_vldq_last_store_inst) {
         m_vldq_last_store_inst = uop.getInstructionSequenceNumber();
         ++m_vldq_stores_since;
      }
      return;
   }
   if (!mop->isVecLoad())
      return;
   const uint64_t a = uop.getAddress().address;
   const uint64_t e = std::max<uint64_t>(uop.getSpanEnd(), a + mop->getMemoryAccessSize());
   if (uop.isFirst()) {
      ++m_vldq_vl_insn;
      if (!assigned) {
         ++m_vldq_vl_ordered;
         return;
      }
      const bool unit = mop->canVecSquash();
      if (unit) {
         ++m_vldq_alloc_unit;
      } else {
         const String dis = mop->getInstruction()->getDisassembly();
         if (dis.find("vlux") != String::npos || dis.find("vlox") != String::npos) ++m_vldq_alloc_indexed;
         else if (dis.find("vlse") != String::npos || dis.find("vlsse") != String::npos) ++m_vldq_alloc_strided;
         else ++m_vldq_alloc_other;
      }
      if (m_vldq_last_inst != UINT64_MAX) {
         const bool st = m_vldq_stores_since > 0;
         if (!m_vldq_last_live) ++m_vldq_pair_dead;
         else if (st)           ++m_vldq_pair_live_store;
         else                   ++m_vldq_pair_live_nostore;
         if (m_vldq_last_live && m_vldq_last_unit && unit && m_vldq_last_end == a) {
            ++m_vldq_pair_unit_adj;
            if (!st) ++m_vldq_pair_unit_adj_nostore;
         }
      }
      const UInt64 in_use = m_vldq_capacity - vec_load_queue;   // 今回分を含む (呼び出しは確保の後)
      m_vldq_occ_sum += in_use;
      if (in_use > m_vldq_occ_max) m_vldq_occ_max = in_use;
      m_vldq_last_inst = uop.getInstructionSequenceNumber();
      m_vldq_last_live = true;
      m_vldq_last_unit = unit;
      m_vldq_last_end  = e;
      m_vldq_stores_since = 0;
   } else if (uop.getInstructionSequenceNumber() == m_vldq_last_inst) {
      if (e > m_vldq_last_end) m_vldq_last_end = e;
   }
}

void RobTimer::vldqStatsRelease(DynamicMicroOp *uop)
{
   if (uop->getInstructionSequenceNumber() == m_vldq_last_inst)
      m_vldq_last_live = false;
}

SubsecondTime RobTimer::doDispatch(SubsecondTime **cpiComponent)
{
   SubsecondTime next_event = SubsecondTime::MaxTime();
   SubsecondTime *cpiFrontEnd = NULL;

   static SubsecondTime missed_icache = SubsecondTime::MaxTime();

   if (frontend_stalled_until <= now)
   {
      m_frontstall_idx = frontstall_t::None;

      uint32_t instrs_dispatched = 0, uops_dispatched = 0;

      if (m_num_in_rob == windowSize) {
         m_frontstall_idx = frontstall_t::RobFull;
      }
      if (m_num_in_rob_head >= robHwSize) {
         m_frontstall_idx = frontstall_t::RobFullHead;
         // printRob(true, false);
         // fprintf (stderr, "ROB head overflow, m_num_in_rob = %ld, rob.size() = %d, m_num_in_rob_head = %ld, windowSize = %ld\n",
         //          m_num_in_rob, rob.size(), m_num_in_rob_head, windowSize);
         // exit (EXIT_FAILURE);
      }

      // while(m_num_in_rob < windowSize)
      while (m_num_in_rob_head < robHwSize)
      {
         // if (m_num_in_rob >= rob.size()) {
         //    fprintf (stderr, "ROB overflow, m_num_in_rob = %ld, rob.size() = %d, m_num_in_rob_head = %ld, windowSize = %ld\n",
         //             m_num_in_rob, rob.size(), m_num_in_rob_head, windowSize);
         //    printRob(true, false);
         //    exit (EXIT_FAILURE);
         // }
         LOG_ASSERT_ERROR(m_num_in_rob < rob.size(), "Expected sufficient uops for dispatching in pre-ROB buffer, but didn't find them");
         RobEntry *entry = &rob.at(m_num_in_rob);
         DynamicMicroOp &uop = *entry->uop;

         // if (uop.getMicroOp()->isVecStore() && vec_store_queue == 0) {
         //    if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         //       fprintf(stderr, "Vector Store Queue Overflow");
         //    }
         //    break;
         // }

         // Dispatch up to 4 instructions
         if (uops_dispatched == dispatchWidth)
            break;
         //    // 低優先度の命令に依存している or 高優先度の命令に依存している
         //    for(size_t idx = 0; idx < uop.getDependenciesLength(); ++idx) {
         //       RobEntry *waiting_entry = this->findEntryBySequenceNumber(uop.getDependency(idx));

         //       bool is_waiting_entry_vector_dest_reg = waiting_entry->uop->getMicroOp()->getDestinationRegistersLength() &&
         //             Sim()->getDecoder()->is_reg_vector(waiting_entry->uop->getMicroOp()->getDestinationRegister(0));
         //       if (is_waiting_entry_vector_dest_reg &&
         //           (waiting_entry->uop->isReserveInst() ||         // 低優先度の命令に依存する命令はLPIQに入れる
         //            waiting_entry->uop->isStrongPriorityInst())) {  // レイテンシが長いであろう超高優先度命令に依存する命令はLPIQに入れる
         //          ROB_DEBUG_PRINTF ("Set Reserve Priority uop_idx=%ld %s\n", uop.getSequenceNumber(), uop.getMicroOp()->toShortString().c_str());
         //          uop.setReserveInst();
         //          break;
         //       }
         //    }
         // }

         // This is actually in the decode stage, there's a buffer between decode and dispatch
         // so we shouldn't do this here.
         //// First instruction can be any size, but second and subsequent ones may only be single-uop
         //// So, if this is not the first instruction, break if the first uop is not also the last
         //if (instrs_dispatched > 0 && !uop.isLast())
         //   break;

         bool iCacheMiss = (uop.getICacheHitWhere() != HitWhere::L1I);
         if (iCacheMiss)
         {
            if (in_icache_miss)
            {
               // We just took the latency for this instruction, now dispatch it
               ROB_DEBUG_PRINTF("-- icache return\n");
               in_icache_miss = false;
            }
            else
            {
               ROB_DEBUG_PRINTF("-- icache miss (%08lx) (%d)\n", uop.getMicroOp()->getInstruction()->getAddress(), uop.getICacheLatency());
               frontend_stalled_until = now + uop.getICacheLatency();
               in_icache_miss = true;
               entry->fetch = now;
               missed_icache = now;
               // Don't dispatch this instruction yet
               cpiFrontEnd = &m_cpiInstructionCache[uop.getICacheHitWhere()];
               break;
            }
         } else {
           missed_icache = now;
         }

         if (m_active_kanata_gen && m_konata_count < m_konata_count_max && !entry->kanata_registered) {
            entry->kanata_registered = true;
            entry->global_sequence_id = m_core->getGlobalSequenceIdAndInc();
            KANATA_PRINTF ("I\t%ld\t%d\t%d\n", entry->global_sequence_id, 0, 0);
            KANATA_PRINTF ("L\t%ld\t%d\t%08lx:%s\n", entry->global_sequence_id, 0,
                           uop.getMicroOp()->getInstruction()->getAddress(),
                           uop.getMicroOp()->getInstruction()->getDisassembly().c_str());
         }

         // 物理レジスタの確保試行
         if (!entry->uop->getRegisterAllocated() && allocateRegister (entry, &cpiFrontEnd)) {
            break;
         }
         entry->uop->setRegisterAllocated();
         // フロントエンドの資源不足によるストールをチェック
         if (checkFrontendStall (entry, &cpiFrontEnd)) {
            break;
         }

         if (entry->front_stall_now) {
            // stall end
            entry->front_stall_now = false;
            KANATA_PRINTF("E\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "RF"); // Resource Full
         }


         // if (!UpdateReservedBindPhyRegAllocation(m_num_in_rob)) {
         //    cpiFrontEnd = &m_cpiVPhyRegFull;
         //    dl::Decoder *dec = Sim()->getDecoder();
         //    dl::Decoder::decoder_reg dest_reg = uop.getMicroOp()->getDestinationRegister(0);
         //    if (dec->is_reg_int(dest_reg)) {
         //       m_frontstall_idx = frontstall_t::IPhyRegFull;
         //    } else if(dec->is_reg_float(dest_reg)) {
         //       m_frontstall_idx = frontstall_t::FPhyRegFull;
         //    } else if (dec->is_reg_vector(dest_reg)){
         //       m_frontstall_idx = frontstall_t::VPhyRegFull;
         //    } else {
         //       LOG_ASSERT_ERROR (false, "Unknown register type.");
         //    }
         //    break;
         // }

         // if (!ReserveVSTQ (m_num_in_rob)) {
         //    cpiFrontEnd = &m_cpiVSTQFull;
         //    m_frontstall_idx = frontstall_t::VSTQFull;
         //    break;
         // }

         entry->fetch = missed_icache;
         entry->dispatched = now;
         if (m_vec_reuse) vreuseDispatch(entry);
         ++m_num_in_rob;
         ++m_rs_entries_used;

         if (uop.isFirst()) {
            ++m_num_in_rob_head;
         }

         const bool vldq_assigned = is_vldq_assign(&uop);
         if (vldq_assigned) {
            --vec_load_queue;
            ++m_num_vldq_alloc;
            // fprintf(stderr, "vec_load_queue descrease: idx=%ld VLDQ=%ld %d %s\n",
            //          entry->uop->getSequenceNumber(), vec_load_queue, entry->uop->isFirst(),
            //    entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
         }
         if (m_cfg_bloom_filter)
            vldqStatsDispatch(uop, vldq_assigned);   // (2026-10-30 #95) タイミング非影響の計装
         if (uop.isFirst() && uop.getMicroOp()->isVector())
            vclsDispatch(entry);                     // (2026-10-31 #96) タイミング非影響の計装
         if (!m_vec_store_inorder && uop.getMicroOp()->isVecStore() && uop.isFirst()) {
            // BUGFIX: dispatch should DECREMENT the available-slot count, not
            // increment it (the vec_load_queue equivalent at line 1100 uses
            // --vec_load_queue, and the checkFrontendStall test treats a small
            // value as "full"). With outstanding_vec_stores=0 (UINT64_MAX),
            // the original "+=" wrapped around to 15 after the first vec store
            // and tripped the threshold permanently, hanging the simulator
            // mid-WAXPBY at the vse64.v issue.  Use -= to match load semantics.
            vec_store_queue -= m_vlen/64;
         }
         if (!uop.getMicroOp()->isVector() && uop.getMicroOp()->isLoad()) {
            --scalar_load_queue;
         }
         if (!uop.getMicroOp()->isVector() && uop.getMicroOp()->isStore()) {
            --scalar_store_queue;
         }

         switch (uop.getMicroOp()->getSubtype()) {
            case MicroOp::UOP_SUBTYPE_FP_ADDSUB :
            case MicroOp::UOP_SUBTYPE_FP_MULDIV :
               m_fpu_num_in_rs++;
               m_statsFPURSMax = std::max(m_statsFPURSMax, m_fpu_num_in_rs);
               break;
            case MicroOp::UOP_SUBTYPE_LOAD :
            case MicroOp::UOP_SUBTYPE_STORE :
               m_lsu_num_in_rs ++;
               m_statsLSURSMax = std::max(m_statsLSURSMax, m_lsu_num_in_rs);
               break;
            case MicroOp::UOP_SUBTYPE_GENERIC :
            case MicroOp::UOP_SUBTYPE_BRANCH :
               m_alu_num_in_rs++;
               m_statsALURSMax = std::max(m_statsALURSMax, m_alu_num_in_rs);
               break;
            case MicroOp::UOP_SUBTYPE_VEC_ARITH :
            case MicroOp::UOP_SUBTYPE_VEC_LOAD :
            case MicroOp::UOP_SUBTYPE_VEC_STORE :
               if (uop.isFirst()) {
                  m_vec_num_in_rs++;
                  // fprintf(stderr, "%ld Allocated VecRS   %ld, NumRS=%ld\n", now.getCycleCount(), uop.getSequenceNumber(), m_vec_num_in_rs);
                  m_statsVECRSMax = std::max(m_statsVECRSMax, m_vec_num_in_rs);
               }
               break;
            default :
               LOG_ASSERT_ERROR(false, "Not expected to this point");
         }

         if (uop.getMicroOp()->isLoad() || uop.getMicroOp()->isStore()) {
            KANATA_PRINTF ("L\t%ld\t%d\tAccess=%08lx,\n", entry->global_sequence_id, 1,
                           uop.getAddress().address);
         }
         if (uop.getMicroOp()->isVector()) {
            KANATA_PRINTF ("L\t%ld\t%d\tPhyReg(%ld),\n", entry->global_sequence_id, 1,
                           m_reg_manager->getAllocVectorRegister());
            if (isUseNonpriVector (m_vec_reserve_policy)) {
               KANATA_PRINTF ("L\t%ld\t%d\tResReg(%ld,%ld),\n", entry->global_sequence_id, 1,
                     m_reg_manager->getNonPriVectorRegisters(),
                     m_reg_manager->getNonPriVectorRegisters() < m_reg_manager->getNonPriMaxVectorRegisters() ? m_reg_manager->getNonPriVectorRegisters() : m_reg_manager->getNonPriMaxVectorRegisters());
            }
         }
         for(unsigned int i = 0; i < uop.getDependenciesLength(); ++i) {
            dl::Decoder *dec = Sim()->getDecoder();
            uint64_t lowestValidSequenceNumber = this->rob.size() > 0 ? this->rob.front().uop->getSequenceNumber() : 0;
            if (uop.getDependency(i) >= lowestValidSequenceNumber) {
               RobEntry *producerEntry = this->findEntryBySequenceNumber(uop.getDependency(i));
               if (dec->is_vsetvl(producerEntry->uop->getMicroOp()->getInstructionOpcode())) {
                  continue;
               }
               // KANATA_PRINTF ("W\t%ld\t%ld\t%d\n", entry->global_sequence_id, producerEntry->global_sequence_id, 0);
            }
         }
         if (uop.isInLPIQ()) {
            KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                        "Wf"); // Wait in FIFO
         } else if (uop.getMicroOp()->isVector()) {
            KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                        "Dv"); // Vector
            KANATA_PRINTF("L\t%ld\t%d\tVecRs=%ld\n", entry->global_sequence_id, 2, m_vec_num_in_rs);
         } else {
            KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                        "Ds");
         }

         // KANATA_PRINTF ("L\t%ld\t%d\tVecPhyregs=%ld\n",
         // entry->global_sequence_id, 2, m_phy_registers[2] - 32);
         m_kanata_generated_in_this_region = true;
         // KANATA_PRINTF ("E\t%ld\t%d\t%s\n", uop.getSequenceNumber(), 0, "F");

         uops_dispatched++;
         if (uop.isLast())
            instrs_dispatched++;

         // std::list<UInt64> *priority_add_queue = m_priority_manager->getPriorityAddQueue();
         // if (std::find(priority_add_queue->begin(), priority_add_queue->end(), uop.getMicroOp()->getInstruction()->getAddress()) != priority_add_queue->end()) {
         //    PropagateHighPriorityBackward(uop.getMicroOp());
         //    priority_add_queue->remove(uop.getMicroOp()->getInstruction()->getAddress());
         // }

         // // if Vector instruction, record the vector register in program order
         // if (uop.getMicroOp()->isVector() && uop.isFirst() && uop.getMicroOp()->getDestinationRegistersLength() > 0) {
         //    dl::Decoder::decoder_reg dest_reg = uop.getMicroOp()->getDestinationRegister(0);
         //    if (Sim()->getDecoder()->is_reg_vector(dest_reg)) {
         //       // Maintain maximum size constraint for vector register history
         //       if (m_vect_dest_reg_table.size() >= m_MAX_VECTOR_REG_HISTORY_SIZE) {
         //          m_vect_dest_reg_table.pop_front();
         //       }
         //       m_vect_dest_reg_table.push_back(vec_reg_hist_entry_t{uop.getMicroOp()->getInstruction()->getAddress(), dest_reg});
         //    }
         // }

         // If uop is already ready, we may need to issue it in the following cycle
         entry->ready = std::max(entry->ready, (now + 1ul).getElapsedTime());
         next_event = std::min(next_event, entry->ready);

         ROB_DEBUG_PRINTF ("DISPATCH uop_idx=%ld %s", entry->uop->getSequenceNumber(), entry->uop->getMicroOp()->toShortString().c_str());

         if (isUseNonpriVector (m_vec_reserve_policy)) {
            ROB_DEBUG_PRINTF (" Priority: %s\n", entry->uop->isReserveInst() ? "RESERVE" :
                                                 entry->uop->isStrongPriorityInst() ? "STRONG" :
                                                 "NORMAL");
         } else {
            ROB_DEBUG_PRINTF ("\n");
         }

         #ifdef ASSERT_SKIP
            LOG_ASSERT_ERROR(will_skip == false, "Cycle would have been skipped but stuff happened");
         #endif


         // Mispredicted branch
         if (uop.getMicroOp()->isBranch() && uop.isBranchMispredicted())
         {
            frontend_stalled_until = SubsecondTime::MaxTime();
            ROB_DEBUG_PRINTF ("-- branch mispredict\n");
            cpiFrontEnd = &m_cpiBranchPredictor;
                        
            break;
         }

      }

      m_cpiCurrentFrontEndStall = cpiFrontEnd;
   }
   else
   {
      // Front-end is still stalled: re-use last CPI component
      cpiFrontEnd = m_cpiCurrentFrontEndStall;
   }


   // Find CPI component corresponding to the first executing instruction
   SubsecondTime *cpiRobHead = findCpiComponent();

   if (cpiFrontEnd)
   {
      // Front-end is stalled
      if (cpiRobHead)
      {
         // Have memory/serialization components take precendence over front-end stalls
         *cpiComponent = cpiRobHead;
      }
      else
      {
         *cpiComponent = cpiFrontEnd;
      }
   }
   else if (m_num_in_rob == windowSize)
   {
      *cpiComponent = cpiRobHead ? cpiRobHead : &m_cpiBase;
   }
   else
   {
      *cpiComponent = &m_cpiBase;
   }


   if (m_num_in_rob == windowSize)
      return next_event; // front-end is effectively stalled so wait for another event
   else
      return std::min(frontend_stalled_until, next_event);
}

// Check if the front-end is stalled
// true: stall, false: not stall
bool RobTimer::checkFrontendStall(RobEntry *entry, SubsecondTime **cpiFrontEnd)
{
   auto uop = entry->uop;

   if ((uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_FP_ADDSUB ||
        uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_FP_MULDIV) &&
       m_fpu_num_in_rs > m_fpu_window_size) {
      ROB_DEBUG_PRINTF(
          "doDispatch : seqId=%ld : FPU Instruction Window Overflow\n",
          uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiFPURSFull;
      m_frontstall_idx = frontstall_t::FPURsFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "FPU Instruction Window Overflow");
      }
      return true;
   }
   if ((uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_GENERIC ||
        uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_BRANCH) &&
       m_alu_num_in_rs > m_alu_window_size) {
      ROB_DEBUG_PRINTF(
          "doDispatch : seqId=%ld : ALU Instruction Window Overflow\n",
          uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiALURSFull;
      m_frontstall_idx = frontstall_t::ALURsFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "ALU Instruction Window Overflow");
      }
      return true;
   }
   if ((uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_LOAD ||
        uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_STORE) &&
       m_lsu_num_in_rs > m_lsu_window_size) {
      ROB_DEBUG_PRINTF(
          "doDispatch : seqId=%ld : LSU Instruction Window Overflow\n",
          uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiLSURSFull;
      m_frontstall_idx = frontstall_t::LSURsFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "LSU Instruction Window Overflow");
      }
      return true;
   }
   if (uop->isFirst() &&
       (uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_VEC_ARITH ||
        uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_VEC_LOAD ||
        uop->getMicroOp()->getSubtype() == MicroOp::UOP_SUBTYPE_VEC_STORE)) {
      if (m_vec_num_in_rs > m_vec_window_size) {
         ROB_DEBUG_PRINTF(
            "doDispatch : seqId=%ld : VEC_ARITH Instruction Window Overflow\n",
            uop->getSequenceNumber());
         *cpiFrontEnd = &m_cpiVECRSFull;
         m_frontstall_idx = frontstall_t::VECRsFull;
         if (!entry->front_stall_now) {
            // stall start
            entry->front_stall_now = true;
            KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                        "RF"); // Resource Full
            KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                        "Vec Arith Instruction Window Overflow");
         }
         // fprintf(stderr, "doDispatch : seqId=%ld : VEC_ARITH Instruction Window Overflow\n",
         //         uop->getSequenceNumber());
         // printRob(true, false);
         return true;
      }
   }

   // VLDQ full
   if (is_vldq_assign(uop) && vec_load_queue == 0) {
      ROB_DEBUG_PRINTF("doDispatch : seqId=%ld : Vector Load Queue overflow\n",
                       uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiVLDQFull;
      m_frontstall_idx = frontstall_t::VLDQFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "VLDQ Instruction Window Overflow");
         // printRob(true, false);
         // exit(EXIT_FAILURE);
      }
      return true;
   }
   // VSTQ full
   if (!m_vec_store_inorder && vec_store_queue < m_vlen / 64) {
      ROB_DEBUG_PRINTF("doDispatch : seqId=%ld : Vector Store Queue overflow\n",
                       uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiVSTQFull;
      m_frontstall_idx = frontstall_t::VSTQFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "VSTQ Instruction Window Overflow");
      }
      return true;
   }
   // Scalar LDQ full
   if (!uop->getMicroOp()->isVector() && uop->getMicroOp()->isLoad() &&
       scalar_load_queue == 0) {
      ROB_DEBUG_PRINTF("doDispatch : seqId=%ld : Scalar Load Queue overflow\n",
                       uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiLDQFull;
      m_frontstall_idx = frontstall_t::LDQFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "SLDQ Instruction Window Overflow");
      }
      return true;
   }
   // Scalar STQ full
   if (!uop->getMicroOp()->isVector() && uop->getMicroOp()->isStore() &&
       scalar_store_queue == 0) {
      ROB_DEBUG_PRINTF("doDispatch : seqId=%ld : Scalar Store Queue overflow\n",
                       uop->getSequenceNumber());
      *cpiFrontEnd = &m_cpiSTQFull;
      m_frontstall_idx = frontstall_t::STQFull;
      if (!entry->front_stall_now) {
         // stall start
         entry->front_stall_now = true;
         KANATA_PRINTF("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0,
                       "RF"); // Resource Full
         KANATA_PRINTF("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2,
                       "SSTQ Instruction Window Overflow");
      }
      return true;
   }

   return false;
}

// --------------------------------
// 予約に失敗した場合はtrueとなる。
// --------------------------------
bool RobTimer::allocateRegister (RobEntry *entry, SubsecondTime **cpiFrontEnd)
{
   DynamicMicroOp *uop = entry->uop;
   if (uop->getMicroOp()->getDestinationRegistersLength() == 0) {
      // vcpop命令など、書き込み=GPR / 読み込み=物理レジスタの場合もチェックする
      return false;
   }

   bool allocate_fail = false;
   dl::Decoder *dec = Sim()->getDecoder();
   dl::Decoder::decoder_reg dest_reg = uop->getMicroOp()->getDestinationRegister(0);

   // (2026-11-14) delayed allocation: ベクトル宛先は dispatch で確保しない(issue 時に vregTryAllocAtIssue)。
   //   解放は従来どおり last uop の commit (ReleaseRegister)。
   if (m_vec_alloc_at_issue && dec->is_reg_vector(dest_reg)) {
      uop->setVecNormalAtAlloc(true);
      return false;
   }

   RegisterManager::AllocResult_t alloc_result = m_reg_manager->AllocateRegister (uop);
   if (!dec->is_reg_vector(dest_reg)) {
      // 整数・浮動小数点レジスタ確保
      if (alloc_result != RegisterManager::AllocSuccess) {
         if (!entry->front_stall_now) {
            // stall start
            entry->front_stall_now = true;
            KANATA_PRINTF ("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "RF"); // Resource Full
            KANATA_PRINTF ("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2, "INT/FP Register Full");
         }
         allocate_fail = true;
         *cpiFrontEnd = &m_cpiSPhyRegFull;
         if (dec->is_reg_int(dest_reg)) {
            m_frontstall_idx = frontstall_t::IPhyRegFull;
         } else if(dec->is_reg_float(dest_reg)) {
            m_frontstall_idx = frontstall_t::FPhyRegFull;
         } else {
            LOG_ASSERT_ERROR (false, "Should Int or float register type.");
         }
      } else if (uop->getMicroOp()->isVector()) {
         UInt64 first_sequence_number = rob[0].uop->getSequenceNumber();

         UInt64 index = 1;
         if (static_cast<SInt64>(first_sequence_number) > static_cast<SInt64>(uop->getSequenceNumber()) - static_cast<SInt64>(index)) {
            return false;
         }
         RobEntry *firstEntry = findEntryBySequenceNumber(uop->getSequenceNumber() - index);
         while (first_sequence_number > uop->getSequenceNumber() - index && !firstEntry->uop->isFirst()) {
            index++;
            firstEntry = findEntryBySequenceNumber(uop->getSequenceNumber() - index);
         }
         if (firstEntry->uop->isReserveInst()) {
            uop->setReserveInst();
         }
         InsertLPIQ (uop, DynamicMicroOp::lpiq_t::RESOLVED);
      }
      return allocate_fail;
   }

   if (isUseNonpriVector (m_vec_reserve_policy)) {
      if (m_vec_reserve_policy != VecReserveParOOO && 
          m_vec_reserve_policy != VecReserveNWindow && 
          m_vec_reserve_policy != VecReserveFlow &&
          m_vec_reserve_policy != VecReserveStatic && uop->isReserveInst()) {
         // ParOOO, Simple, Staticの場合は物理レジスタを確保しない
         // 予約に回る命令であれば、LPIQに格納する
         // LPIQに入れるべき命令の場合
         if (alloc_result == RegisterManager::AllocSuccess) {
            // 予約用のレジスタの確保に成功した場合: 確保したうえでLPIQに入る
            InsertLPIQ (uop, DynamicMicroOp::lpiq_t::RESOLVED);
         } else if (alloc_result == RegisterManager::AllocChain) {
            // Firstではない命令は、Firstの命令の結果に依存している
            InsertLPIQ (uop, DynamicMicroOp::lpiq_t::CHAIN);
         } else if (alloc_result == RegisterManager::AllocReserve) {
            // 予約用のレジスタを確保した場合
            InsertResRegLPIQ (uop);
         } else {
            // 物理レジスタを確保し転向を期待する場合
            InsertTransRegLPIQ (uop);
         }
      } else {
         if (alloc_result == RegisterManager::AllocFull) {
            // uop->setReserveInst();
            allocate_fail = true;
            *cpiFrontEnd = &m_cpiVPhyRegFull;
         } else if (alloc_result == RegisterManager::AllocChain) {
            // fprintf (stderr, "Chain Entry check: %ld, %d\n", entry->uop->getSequenceNumber(), entry->uop->getMicroOp()->UopIdx());
            // backward-walk to the group's first uop, bounded by the ROB front.
            // If the first uop already retired (degenerate tiny-VLDQ ordering), stop gracefully
            // instead of asserting inside findEntryBySequenceNumber.
            UInt64 index = 1;
            UInt64 rob_front_seq = rob[0].uop->getSequenceNumber();
            RobEntry *firstEntry = NULL;
            while (entry->uop->getSequenceNumber() - index >= rob_front_seq) {
               firstEntry = findEntryBySequenceNumber(entry->uop->getSequenceNumber() - index);
               if (firstEntry->uop->isFirst()) break;
               index++;
            }
            if (firstEntry && firstEntry->uop->isFirst() && firstEntry->uop->isReserveInst()) {
               uop->setReserveInst();
            }
         }
      }
   } else if (m_vec_reserve_policy == vec_reserve_policy_t::VecReserveWhenFull) {
      // 物理レジスタの確保試行
      if (alloc_result == RegisterManager::AllocFull) {
         dl::Decoder *dec = Sim()->getDecoder();
         dl::Decoder::decoder_reg dest_reg = uop->getMicroOp()->getDestinationRegister(0);
         if (dec->is_reg_vector(dest_reg)){
            m_frontstall_idx = frontstall_t::VPhyRegFull;
         } else {
            LOG_ASSERT_ERROR (false, "Unknown register type.");
         }
         if (!entry->front_stall_now) {
            // stall start
            entry->front_stall_now = true;
            KANATA_PRINTF ("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "RF"); // Resource Full
            KANATA_PRINTF ("L\t%ld\t%d\t%s Register Full\n", entry->global_sequence_id, 2,
                  dec->is_reg_int(dest_reg) ? "INT" : dec->is_reg_float(dest_reg) ? "FP" : "VEC");
         }
         *cpiFrontEnd = &m_cpiVPhyRegFull;
         allocate_fail = true;
      }
   } else {
      // 物理レジスタの確保試行
      if (alloc_result == RegisterManager::AllocFull) {
         dl::Decoder *dec = Sim()->getDecoder();
         dl::Decoder::decoder_reg dest_reg = uop->getMicroOp()->getDestinationRegister(0);
         if (dec->is_reg_vector(dest_reg)){
            m_frontstall_idx = frontstall_t::VPhyRegFull;
         } else {
            LOG_ASSERT_ERROR (false, "Unknown register type.");
         }
         if (!entry->front_stall_now) {
               // stall start
               entry->front_stall_now = true;
               KANATA_PRINTF ("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "RF"); // Resource Full
               KANATA_PRINTF ("L\t%ld\t%d\t%s Register Full\n", entry->global_sequence_id, 2,
                     dec->is_reg_int(dest_reg) ? "INT" : dec->is_reg_float(dest_reg) ? "FP" : "VEC");
         }
         *cpiFrontEnd = &m_cpiVPhyRegFull;
         allocate_fail = true;
      }
   }

   // (2026-11-01 #96 案b) ordered set 命令の宛先を、より古い未発行の命令がまだ読む (WAR) なら、
   //   in-place 上書きをやめて物理レジスタを追加確保する。確保できなければ dispatch を止める。
   if (m_cfg_ordered_war_rename && !allocate_fail && uop->getMicroOp()->isFirst() && uop->isUseReserveRegisterGroup()
       && dec->is_reg_vector(dest_reg) && hasOlderUnissuedReader(dest_reg)) {
      if (m_reg_manager->AllocateNormalVecRegister(uop) == RegisterManager::AllocFull) {
         allocate_fail = true;
         *cpiFrontEnd = &m_cpiVPhyRegFull;
      } else {
         entry->war_renamed = true;
         ++m_war_rename_count;
      }
   }

   // item(A-fix, 2026-07-07): vec dest の確保が成立したら「first uop が normal 群か(=実レジスタ確保)」を
   // 全 uop へ記録。first は自身の判定、非first は first の記録を継承。release/再カウントはこれを見る。
   if (!allocate_fail
       && uop->getMicroOp()->getDestinationRegistersLength() != 0
       && Sim()->getDecoder()->is_reg_vector(uop->getMicroOp()->getDestinationRegister(0))) {
      if (uop->getMicroOp()->isFirst()) {
         uop->setVecNormalAtAlloc(uop->isUseNormalRegisterGroup());
      } else {
         // backward-walk to the group's first uop, bounded by the ROB front.
         // If the first uop already retired (degenerate tiny-VLDQ ordering), fall back to
         // this uop's own register-group classification instead of asserting.
         UInt64 fidx = 1;
         UInt64 rob_front_seq = rob[0].uop->getSequenceNumber();
         RobEntry *fe = NULL;
         while (uop->getSequenceNumber() - fidx >= rob_front_seq) {
            fe = findEntryBySequenceNumber(uop->getSequenceNumber() - fidx);
            if (fe->uop->isFirst()) break;
            fidx++;
         }
         if (fe && fe->uop->isFirst()) {
            uop->setVecNormalAtAlloc(fe->uop->getVecNormalAtAlloc());
            entry->war_renamed = fe->war_renamed;   // (2026-11-01 #96 案b)
         } else {
            uop->setVecNormalAtAlloc(uop->isUseNormalRegisterGroup());
         }
      }
   }

   return allocate_fail;
}

// (2026-10-31 #96) 動的ベクトル命令を reordered set / ordered set / ベクトルの宛先なし に分類して数える。
//   分類は allocateRegister が記録した getVecNormalAtAlloc (is_dyn_inorder_vecload・releaseRegister と同じ基準)。
void RobTimer::vclsDispatch(RobEntry *entry)
{
   DynamicMicroOp &uop = *entry->uop;
   const MicroOp *mop = uop.getMicroOp();
   if (mop->getInstruction()->getDisassembly().compare(0, 4, "vset") == 0) { ++m_vcls_vset; return; }
   const int k = mop->isVecLoad() ? 0 : (mop->isVecStore() ? 1 : 2);
   const bool vdest = mop->getDestinationRegistersLength() != 0
                      && Sim()->getDecoder()->is_reg_vector(mop->getDestinationRegister(0));
   const int s = !vdest ? 2 : (uop.getVecNormalAtAlloc() ? 0 : 1);
   ++m_vcls[k][s];
   entry->vinf_cls = k * 3 + s;
   vinfTick();
   if (s < 2) { ++m_vinf_cur[s]; m_vinf_max[s] = std::max(m_vinf_max[s], m_vinf_cur[s]); }
   ++m_vinf_cur[2]; m_vinf_max[2] = std::max(m_vinf_max[2], m_vinf_cur[2]);
}

// (2026-11-01 #96 案b) dispatch 中の命令より古い、未発行の uop がベクトルレジスタ r を読むか
bool RobTimer::hasOlderUnissuedReader(dl::Decoder::decoder_reg r)
{
   for (uint64_t i = 0; i < m_num_in_rob; ++i) {
      RobEntry *e = &rob.at(i);
      if (e->done != SubsecondTime::MaxTime() || e->uop->isVirtuallyIssued()) continue;
      const MicroOp *m = e->uop->getMicroOp();
      for (uint32_t si = 0; si < m->getSourceRegistersLength(); si++)
         if (m->getSourceRegister(si) == r) return true;
   }
   return false;
}

// (2026-10-31 #96) in-flight 数をサイクル重み付きで積算する。in-flight 数を変える直前と doIssue の先頭で呼ぶ。
void RobTimer::vinfTick()
{
   const UInt64 cyc = now.getCycleCount();
   if (cyc <= m_vinf_last_cyc) return;
   const UInt64 dt = cyc - m_vinf_last_cyc;
   for (int s = 0; s < 3; ++s) m_vinf_sum[s] += m_vinf_cur[s] * dt;
   m_vinf_hist[std::min<UInt64>(m_vinf_cur[0] / 8, 16)] += dt;
   m_vinf_cycles += dt;
   m_vinf_last_cyc = cyc;
}

void RobTimer::releaseRegister (RobEntry *entry)
{
   if (!isUseNonpriVector (m_vec_reserve_policy)) {
      m_reg_manager->ReleaseRegister (entry->uop);
      return;
   }

   // 非優先命令の持っているレジスタは解放時に、LPIQ内のレジスタを渡す
   dl::Decoder *dec = Sim()->getDecoder();
   bool hasVecDestRegister = entry->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
       entry->uop->isLast() &&
       dec->is_reg_vector(entry->uop->getMicroOp()->getDestinationRegister(0));
   if (!hasVecDestRegister) {
      m_reg_manager->ReleaseRegister (entry->uop);
      return;
   }

   if (isUseNonpriVector(m_vec_reserve_policy) &&
         !entry->uop->getVecNormalAtAlloc()) {
      // 確保時に実レジスタ未確保(reserve群)だった=解放しない (A-fix, 2026-07-07)。
      // last uop の reserve 状態でなく alloc 時の記録で判定 → 多uop の first/last 不整合でも会計整合。
      return;
   }

   if (!entry->uop->getVecNormalAtAlloc()) {  // (A-fix) alloc 時の記録で判定
      if (unlikely(m_reg_manager->ReleaseRegister (entry->uop))) {
         printRob(true, false);
         LOG_ASSERT_ERROR(false, "Cycle=%ld ReleaseRegister failed", now.getCycleCount());
      }
      bool lowpri_reg_pass_succeeded = false;
      for (auto &f : m_lpiq_fifo) {
         RobEntry *lpiq_entry = findEntryBySequenceNumber(f);
         if (lpiq_entry->uop->isInLPIQ() &&
             lpiq_entry->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
             dec->is_reg_vector(lpiq_entry->uop->getMicroOp()->getDestinationRegister(0)) &&
             lpiq_entry->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESREG) {
            lpiq_entry->uop->setCommitDependency(DynamicMicroOp::lpiq_t::RESOLVED);
            ROB_DEBUG_PRINTF (" LPIQ physical register obtained : uop_idx=%ld %s\n",
                              lpiq_entry->uop->getSequenceNumber(),
                              lpiq_entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
            lowpri_reg_pass_succeeded = true;
            KANATA_PRINTF ("W\t%ld\t%ld\t%d\n",
                     entry->global_sequence_id,
                     lpiq_entry->global_sequence_id, 0);
            break;
         }
      }
      if (!lowpri_reg_pass_succeeded) {
         // 渡す予約命令が無いので、物理レジスタに戻す
         if (unlikely(m_reg_manager->ForceReleaseVoctorRegister())) {
            printRob(true, false);
            LOG_ASSERT_ERROR(false, "ForceReleaseVoctorRegister failed");
         }
      }
   } else {
      // isUseNormalRegisterGroup()
      // 通常の命令ではあるが、LPIQ内に通常物理レジスタの予約転向を待っている命令が存在している場合
      bool lowpri_reg_pass_succeeded = false;
      for (auto &f : m_lpiq_fifo) {
         RobEntry *lpiq_entry = findEntryBySequenceNumber(f);
         if (lpiq_entry->uop->isInLPIQ() &&
             lpiq_entry->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
             dec->is_reg_vector(lpiq_entry->uop->getMicroOp()->getDestinationRegister(0)) &&
             lpiq_entry->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::TRANSREG) {
            lpiq_entry->uop->setCommitDependency(DynamicMicroOp::lpiq_t::RESOLVED);
            ROB_DEBUG_PRINTF (" LPIQ physical register obtained : uop_idx=%ld %s\n",
                              lpiq_entry->uop->getSequenceNumber(),
                              lpiq_entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
            KANATA_PRINTF ("W\t%ld\t%ld\t%d\n",
                     entry->global_sequence_id,
                     lpiq_entry->global_sequence_id, 0);
            lowpri_reg_pass_succeeded = true;
            break;
         }
      }
      if (!lowpri_reg_pass_succeeded) {
         // 渡す予約命令が無いので、物理レジスタに戻す
         if (unlikely(m_reg_manager->ForceReleaseVoctorRegister())) {
            printRob(true, false);
            LOG_ASSERT_ERROR(false, "ForceReleaseVoctorRegister failed");
         }
      }
   }
}


void RobTimer::issueInstruction(uint64_t idx, SubsecondTime &next_event)
{
   RobEntry *entry = &rob[idx];
   DynamicMicroOp &uop = *entry->uop;

   if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
      std::cout <<"ISSUE    "<< "(" << entry->uop->getSequenceNumber() << ") " <<
               entry->uop->getMicroOp()->toShortString()<<"   latency="<<uop.getExecLatency()<<std::endl;
   }

   if ((uop.getMicroOp()->isLoad() || uop.getMicroOp()->isStore())
       && uop.getDCacheHitWhere() == HitWhere::UNKNOWN) {
      uint64_t access_size_scale = uop.getMicroOp()->isVector() ? uop.getNumMergedInst() + 1 : 1;

      // Temporary: see which address a given instruction's load uop issues with
      {
         static const char *dbg_env = getenv("SNIPER_DEBUG_MEM_PC");
         static const uint64_t dbg_pc = dbg_env ? strtoull(dbg_env, NULL, 0) : 0;
         static uint32_t dbg_shown = 0;
         uint64_t ins_addr = uop.getMicroOp()->getInstruction() ? uop.getMicroOp()->getInstruction()->getAddress() : 0;
         if (dbg_pc && ins_addr == dbg_pc && dbg_shown < 10)
         {
            printf("[ISSUEDBG] ins=%lx uop_addr=%lx size=%u load=%d\n",
                   (unsigned long)ins_addr, (unsigned long)uop.getAddress().address,
                   uop.getMicroOp()->getMemoryAccessSize(), (int)uop.getMicroOp()->isLoad());
            fflush(stdout);
            dbg_shown++;
         }
      }
      MemoryResult res = m_core->accessMemory(
          Core::NONE,
          uop.getMicroOp()->isVector() ? (uop.getMicroOp()->isLoad() ? Core::READ_VEC : Core::WRITE_VEC) :
          uop.getMicroOp()->isLoad() ? Core::READ : Core::WRITE,
          uop.getAddress().address,
          NULL,
          uop.getMicroOp()->getMemoryAccessSize() * access_size_scale,
          Core::MEM_MODELED_RETURN,
          uop.getMicroOp()->getInstruction() ? uop.getMicroOp()->getInstruction()->getAddress() : static_cast<uint64_t>(NULL),
          uop.getSequenceNumber(),
          now.getElapsedTime(),
          false  // 通常アクセスでプリフェッチを発生させると、ProcessMemOpFromCoreがループしてLockを取得できない
      );
      
      uint64_t latency = SubsecondTime::divideRounded(res.latency, now.getPeriod());
      m_previous_latency = latency;
      m_previous_hit_where = res.hit_where;

      if (m_mem_access_heatmap) {
         logMemAccessFootprintCsv(uop, uop.getAddress().address);
      }

      if (uop.getMicroOp()->isVecLoad()) {
         UpdateVecDCacheStats(&uop, res.hit_where);
      }

      if (uop.getMicroOp()->isVecLoad()) {
         DynamicMicroOp *last_uop = &uop;
         last_uop->setCacheLastHitAnd (res.hit_where != HitWhere::where_t::DRAM);
         if (!uop.isLast()) {
            // fprintf(stderr, "uop_max_latency seq_idx=%ld, uop_idx=%d, num_uop=%d\n",
            //         uop.getSequenceNumber(), uop.getMicroOp()->UopIdx(), uop.getMicroOp()->NumUop());
            size_t last_offset = 1;
            RobEntry *uop_last_entry = this->findEntryBySequenceNumber(uop.getSequenceNumber() + last_offset);
            last_uop = uop_last_entry->uop;
            while (!last_uop->isLast()) {
               last_offset++;
               uop_last_entry = this->findEntryBySequenceNumber(uop.getSequenceNumber() + last_offset);
               last_uop = uop_last_entry->uop;
            };
         } else {
            // Last uop
            UpdateVecLoadHit (uop.getCacheLastHitAnd(), uop.isReserveInst());
         }
      }

      if (isUseNonpriVector (m_vec_reserve_policy)) {
         if (uop.getMicroOp()->isVecLoad()) {
            DynamicMicroOp *last_uop = &uop;
            if (!uop.isLast()) {
               // fprintf(stderr, "uop_max_latency seq_idx=%ld, uop_idx=%d, num_uop=%d\n",
               //         uop.getSequenceNumber(), uop.getMicroOp()->UopIdx(), uop.getMicroOp()->NumUop());
               size_t last_offset = 1;
               RobEntry *uop_last_entry = this->findEntryBySequenceNumber(uop.getSequenceNumber() + last_offset);
               last_uop = uop_last_entry->uop;
               while (!last_uop->isLast()) {
                  last_offset++;
                  uop_last_entry = this->findEntryBySequenceNumber(uop.getSequenceNumber() + last_offset);
                  last_uop = uop_last_entry->uop;
               };
            }

            // fprintf(stderr, "uop_max_latency pc = %08lx, uop_idx=%ld, trying to update %ld, max_latency=%ld : ",
            //         uop.getMicroOp()->getInstruction()->getAddress(),
            //         uop.getSequenceNumber(),
            //         last_uop->getSequenceNumber(),
            //         latency);
            if (last_uop->getMemMaxLatency() < latency) {
               // fprintf(stderr, "updated: %ld -> %ld\n", last_uop->getMemMaxLatency(), latency);
               last_uop->setMemMaxLatency(latency);
            } else {
               // fprintf(stderr, "\n");
            }
            // reserve miss 検出用の hit_where 信号を last_uop に累積 (2026-07-07, item(A))。
            // L1/L2 ヒットを Hit、L3/DRAM を Miss とする(L2 まで OoO で隠せる想定)。
            last_uop->setCacheHitWithinL2And (
                res.hit_where == HitWhere::where_t::L1_OWN ||
                res.hit_where == HitWhere::where_t::L1_SIBLING ||
                (!m_cfg_trigger_l1_only &&  // (2026-07-14) L1-only 時は L2 hit を miss 扱い
                 (res.hit_where == HitWhere::where_t::L2_OWN ||
                  res.hit_where == HitWhere::where_t::L2_SIBLING)));

            if (uop.isLast()) {
               ROB_DEBUG_PRINTF ("uop_max_latency: last pc = %08lx, uop_idx=%ld, max_latency=%ld\n",
                     uop.getMicroOp()->getInstruction()->getAddress(),
                     uop.getSequenceNumber(),
                     uop.getMemMaxLatency());
               bool vec_miss;
               // 旧: getMemMaxLatency()(待ち行列込みレイテンシ)→ 待ち行列律速 load が誤ミス判定→トリガ振動。
               // 新: getCacheHitWithinL2And()(純 hit_where, L1/L2=Hit)で待ち行列の影響を排除。
               bool update = m_mem_stats->Update (uop.getMicroOp()->getInstruction()->getAddress(), uop.getCacheHitWithinL2And(), vec_miss);

               if (entry->kanata_registered) {
                  KANATA_PRINTF ("L\t%ld\t%d\tMemMaxLatency=%ld\n", entry->global_sequence_id, 2, uop.getMemMaxLatency());
               }

               if ((m_vec_reserve_policy == VecReserveParOOO) && update) {
                  // 命令の属性を変更させるかどうかをチェックする
                  // Search any of dependent instruction is already High priority
                  bool high_priority_dependent = false;
                  for (size_t idx = 0; idx < entry->getNumDependants(); ++idx) {
                     RobEntry *depEntry = entry->getDependant(idx);
                     auto pc = depEntry->uop->getMicroOp()->getInstruction()->getAddress();
                     if (m_priority_manager->getPriority(pc) == PriorityManager::inst_priority_t::High ||
                         m_priority_manager->getPriority(pc) == PriorityManager::inst_priority_t::HighOrigin) {
                        high_priority_dependent = true;
                        break;
                     }
                  }
                  if (vec_miss || (!vec_miss && !high_priority_dependent)) {
                     // Update case
                     //  1. Vector Miss: Update the table
                     //  2. Vector Hit(remove target) and dependent instruction doesn't include High priority

                     UInt64 replaced_pc = 0;
                     auto result = m_priority_manager->UpdateInstPriority (uop.getMicroOp(), vec_miss, replaced_pc);
                     if (result == pri_upd_result_t::Added) {
                        m_priority_manager->AddHighInst(uop.getMicroOp()->getInstruction()->getAddress());
                        if (replaced_pc != 0) {
                           m_mem_stats->Remove(replaced_pc);
                        }
                     }

                     if (entry->kanata_registered) {
                        KANATA_PRINTF ("L\t%ld\t%d\tMemStatus=%s\n", entry->global_sequence_id, 2, result == pri_upd_result_t::Added ? "Added" : "Removed");
                     }
                  }
               }
            }
         }
      }
      uop.setExecLatency(uop.getExecLatency() + latency); // execlatency already contains bypass latency
      uop.setDCacheHitWhere(res.hit_where);

      if (m_pref_target_log == 0 || uop.getMicroOp()->getInstruction()->getAddress() == m_pref_target_log) {
         static UInt64 last_address = 0;
         ROB_DEBUG_PRINTF ("memory_access : 0x%08lx,0x%08lx,%ld,%d,%s,last=%lx\n",
                  uop.getMicroOp()->getInstruction()->getAddress(),
                  uop.getAddress().address,
                  latency,
                  uop.getDCacheHitWhere(),
                  HitWhereString(uop.getDCacheHitWhere()),
                  uop.getAddress().address - last_address);
         last_address = uop.getAddress().address;
      }
   }



   if (uop.getMicroOp()->isLoad() && !uop.getMicroOp()->isVector())
   {
      load_queue.getCompletionTime(now, uop.getExecLatency() * now.getPeriod(), uop.getAddress().address);
   }
   else if (uop.getMicroOp()->isStore() && !uop.getMicroOp()->isVector())
   {
      store_queue.getCompletionTime(now, uop.getExecLatency() * now.getPeriod(), uop.getAddress().address);
   }

   uint64_t additional_latency = uop.getVectorIssueMax() - 1;
   if (uop.getMicroOp()->isVecMem() &&
       !uop.getMicroOp()->canVecSquash()) {
     // Gather / Scatter
     additional_latency = 0;
   }

   ComponentTime cycle_depend = now + uop.getExecLatency();        // When result is available for dependent instructions
   ComponentTime cycle_done_raw = cycle_depend;
   if (uop.getMicroOp()->isVector()) {
     cycle_done_raw.addCycleLatency(additional_latency);
   }
   SubsecondTime cycle_done = cycle_done_raw + 1ul;  // When the instruction can be committed


   if (uop.getMicroOp()->isLoad())
   {
      m_loads_count++;
      m_loads_latency += uop.getExecLatency() * now.getPeriod();
   }
   else if (uop.getMicroOp()->isStore())
   {
      m_stores_count++;
      m_stores_latency += uop.getExecLatency() * now.getPeriod();
   }

   if (uop.getMicroOp()->isStore())
   {
      last_store_done = std::max(last_store_done, cycle_done);
      cycle_depend = now + 1ul;                          // For stores, forward the result immediately
      // Stores can be removed from the ROB once they're issued to the memory hierarchy
      // Dependent operations such as SFENCE and synchronization instructions need to wait until last_store_done
      cycle_done = now + 1ul;

      LOG_ASSERT_ERROR(entry->addressReady <= entry->ready, "%ld: Store address cannot be ready (%ld) later than the whole uop is (%ld)",
                       entry->uop->getSequenceNumber(), entry->addressReady.getPS(), entry->ready.getPS());
   }

   if (m_rob_contention)
      m_rob_contention->doIssue(uop);

   entry->issued = now;
   entry->done = cycle_done;

   if (entry->kanata_registered) {
      KANATA_PRINTF ("E\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "Wf");
      if (uop.isPreloadDone()) {
         KANATA_PRINTF ("E\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "P");
      }
      if (uop.getMicroOp()->isVector()) {
         KANATA_PRINTF ("L\t%ld\t%d\tVecRs=%ld\n", entry->global_sequence_id, 2, m_vec_num_in_rs);
         KANATA_PRINTF ("E\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "Dv"); // Vector
      } else {
         KANATA_PRINTF ("E\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "Ds");
      }
      KANATA_PRINTF ("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "X");
      m_kanata_generated_in_this_region = true;
   }

   next_event = std::min(next_event, entry->done);

   --m_rs_entries_used;

   switch (entry->uop->getMicroOp()->getSubtype()) {
      case MicroOp::UOP_SUBTYPE_FP_ADDSUB :
      case MicroOp::UOP_SUBTYPE_FP_MULDIV :
         m_fpu_num_in_rs--;
         break;
      case MicroOp::UOP_SUBTYPE_LOAD :
      case MicroOp::UOP_SUBTYPE_STORE :
         m_lsu_num_in_rs--;
         break;
      case MicroOp::UOP_SUBTYPE_GENERIC :
      case MicroOp::UOP_SUBTYPE_BRANCH :
         m_alu_num_in_rs--;
         break;
      case MicroOp::UOP_SUBTYPE_VEC_ARITH :
      case MicroOp::UOP_SUBTYPE_VEC_LOAD :
      case MicroOp::UOP_SUBTYPE_VEC_STORE :
         if (uop.isLast()) {
            // fprintf(stderr, "%ld Deallocated VecRS %ld, NumRS=%ld\n", now.getCycleCount(), uop.getSequenceNumber(), m_vec_num_in_rs);
            m_vec_num_in_rs--;
         }
         break;
      default :
         LOG_ASSERT_ERROR(false, "Not expected to this point");
   }

   for(size_t idx = 0; idx < entry->getNumDependants(); ++idx)
   {
      RobEntry *depEntry = entry->getDependant(idx);
      // if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
      //    printf("inst_seqnum = %ld, dep_seqnum = %ld\n", entry->uop->getSequenceNumber(),
      //                                                    depEntry->uop->getSequenceNumber());
      // }
      LOG_ASSERT_ERROR(depEntry->uop->getDependenciesLength()> 0, "??");

      // Remove uop from dependency list and update readyMax

      // [DISAMBIG-HAZARD] determine whether this producer is a memory dep
      // of depEntry. We check the resolving uop's seqnr against depEntry's
      // separately-tracked memory-dep list.
      bool is_mem_dep_resolution = false;
      for (uint32_t mi = 0; mi < depEntry->uop->getNumMemoryDependencies(); ++mi) {
         if (depEntry->uop->getMemoryDependency(mi) == uop.getSequenceNumber()) {
            is_mem_dep_resolution = true;
            break;
         }
      }

      SubsecondTime contribReady;
      if (entry->uop->getSequenceNumber() + 1 == depEntry->uop->getSequenceNumber() &&
          entry->uop->getMicroOp()->getInstruction()->getAddress() == depEntry->uop->getMicroOp()->getInstruction()->getAddress()) {
         // ベクトル命令において、分解された命令間の順番依存では、latencyの情報を使用して解放するのではなく、
         // 即時解放しなければならない
         contribReady = SubsecondTime::Zero();
         depEntry->readyMax = std::max(depEntry->readyMax, contribReady);
      } else {
         contribReady = cycle_depend.getElapsedTime();
         depEntry->readyMax = std::max(depEntry->readyMax, contribReady);
      }
      if (is_mem_dep_resolution) {
         if (contribReady > depEntry->memReadyMax) {
            depEntry->memReadyMax = contribReady;
            depEntry->lastMemDepStorePc = entry->uop->getMicroOp()->getInstruction()->getAddress();
            depEntry->lastMemDepAddr = entry->uop->getAddress().address;
         }
      } else {
         if (contribReady > depEntry->regReadyMax) {
            depEntry->regReadyMax = contribReady;
            // earliest-data-ready を伝播(ロードの非gated 最早データ ready 時刻)
         }
      }
      depEntry->uop->removeDependency(uop.getSequenceNumber());

      // If all dependencies are resolved, mark the uop ready
      if (depEntry->uop->getDependenciesLength() == 0)
      {
         depEntry->ready = depEntry->readyMax;
         //std::cout<<"    ready @ "<<depEntry->ready<<std::endl;
      }

      // For stores, check if their address has been produced
      if (depEntry->uop->getMicroOp()->isStore() && depEntry->addressReady == SubsecondTime::MaxTime())
      {
         bool ready = true;
         for(unsigned int i = 0; i < depEntry->getNumAddressProducers(); ++i)
         {
            uint64_t addressProducer = depEntry->getAddressProducer(i);
            RobEntry *prodEntry = addressProducer >= this->rob.front().uop->getSequenceNumber()
                                ? this->findEntryBySequenceNumber(addressProducer) : NULL;

            if (prodEntry == entry)
            {
               // The instruction we just executed is producing an address. Update the store's addressReadyMax
               depEntry->addressReadyMax = std::max(depEntry->addressReadyMax, cycle_depend.getElapsedTime());
            }

            if (prodEntry && prodEntry->done == SubsecondTime::MaxTime())
            {
               // An address producer has not yet been issued: address remains not ready
               ready = false;
            }
         }

         if (ready)
         {
            // We did not find any address producing instructions that have not yet been issued.
            // Store address will be ready at addressReadyMax
            depEntry->addressReady = depEntry->addressReadyMax;
         }
      }
   }

   // After issuing a mispredicted branch: allow the ROB to refill after flushing the pipeline
   if (uop.getMicroOp()->isBranch() && uop.isBranchMispredicted())
   {
      frontend_stalled_until = now + (misprediction_penalty - 2); // The frontend needs to start 2 cycles earlier to get a total penalty of <misprediction_penalty>
      if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         std::cout<<"-- branch resolve"<<std::endl;
      }
   }

   if (uop.getMicroOp()->isVector() && !uop.getMicroOp()->isVecMem()) {
      ROB_DEBUG_PRINTF("UpdateInorderStats : %08lx, Inorder=%d\n",
                       uop.getMicroOp()->getInstruction()->getAddress(), m_1st_issue_in_cycle);
      UpdateInorderStats (uop.getMicroOp()->getInstruction()->getAddress(), m_1st_issue_in_cycle);
      m_1st_issue_in_cycle = false;
   }

   // Update the statistics
   if (uop.getMicroOp()->isVector()) {
      UpdateVectorLatencyStats (&uop);
      // ベクトル命令の発行をトレース
   }
}

SubsecondTime RobTimer::doIssue()
{
   uint64_t num_issued = 0;
   SubsecondTime next_event = SubsecondTime::MaxTime();
   bool head_of_queue = true, no_more_load = false, no_more_store = false, have_unresolved_store = false;

   // Vec/Scalar Inorder Protocl
   // inorder : Whole instruction inorder
   // dyn_vector_inorder
   bool dyn_inorder = inorder;

   bool vector_someone_cant_be_issued = false;
   bool vector_store_someone_cant_be_issued = false;

   if (m_rob_contention)
      m_rob_contention->initCycle(now);

   bool inhead_vector_existed = false;
   bool inhead_vecmem_existed = false;

   bool v_to_s_fenced = false;
   UInt64  l1d_block_size = Sim()->getCfg()->getInt("perf_model/l1_dcache/cache_block_size");

   std::fill(m_bank_info.begin(), m_bank_info.end(), 0);

   bool vector_someone_wait_issue = false;
   bool scalar_someone_wait_issue = false;
   vinfTick();   // (2026-10-31 #96)
   bool vload_someone_wait_issue = false;   // (2026-11-01 #96) より古い未発行のベクトルロード
   uint32_t wait_vsrc_mask = 0;             // (2026-11-01 #96) より古い未発行 uop が読むベクトルレジスタ (v0..v31)

   m_show_rob = false;

   if (m_vec_alloc_at_issue) {
      m_oldest_unalloc_seq = UINT64_MAX;
      dl::Decoder *odec = Sim()->getDecoder();
      for (uint64_t j = 0; j < m_num_in_rob; ++j) {
         RobEntry *e = &rob.at(j);
         if (e->uop->isFirst() && !e->vreg_alloc_done &&
             e->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
             odec->is_reg_vector(e->uop->getMicroOp()->getDestinationRegister(0))) {
            m_oldest_unalloc_seq = e->uop->getSequenceNumber();
            break;
         }
      }
   }

   for(uint64_t i = 0; i < m_num_in_rob; ++i)
   {
      RobEntry *entry = &rob.at(i);
      DynamicMicroOp *uop = entry->uop;

      // Vector Inorder Protocol:
      // vector_inorder=true : Arith/Mem Vector issued in-order
      // lsu_inorder: Mem Vector issued in-order
      bool dyn_vector_inorder = vector_inorder;
      if ((m_vec_reserve_policy == VecReserveParOOO || 
           m_vec_reserve_policy == VecReserveNWindow ||
           m_vec_reserve_policy == VecReserveFlow ||
           m_vec_reserve_policy == VecReserveStatic) &&
          uop->isUseReserveRegisterGroup()) {
         // ReserveInorderモードで、Inorder指定された命令は強制的にインオーダモードになる
         dyn_vector_inorder = true;
      }

      inhead_vecmem_existed |= uop->getMicroOp()->isVecMem();

      if (entry->done != SubsecondTime::MaxTime())
      {
         next_event = std::min(next_event, entry->done);
         continue;                     // already done
      }

      next_event = std::min(next_event, entry->ready);


      // See if we can issue this instruction

      bool canIssue = false;

      if (entry->ready > now) {
         canIssue = false;          // blocked by dependency
         // vector_someone_cant_be_issued = dyn_vector_inorder;
      }
      else if ((no_more_load && uop->getMicroOp()->isLoad()) || (no_more_store && uop->getMicroOp()->isStore()))
         canIssue = false;          // blocked by mfence

      else if (uop->getMicroOp()->isSerializing())
      {
         if (head_of_queue && last_store_done <= now)
            canIssue = true;
         else
            break;
      }

      else if (uop->getMicroOp()->isMemBarrier())
      {
         if (head_of_queue && last_store_done <= now)
            canIssue = true;
         else
            // Don't issue any memory operations following a memory barrier
            no_more_load = no_more_store = true;
            // FIXME: L/SFENCE
      }

      else if (!m_rob_contention && num_issued == dispatchWidth) {
        std::cout << "  dispatch Width exceeded\n";
         canIssue = false;          // no issue contention: issue width == dispatch width
      }
      else if (uop->getMicroOp()->isLoad() && !uop->getMicroOp()->isVector() && !load_queue.hasFreeSlot(now)) {
         // LDQ full
         ROB_DEBUG_PRINTF ("Scalar Load Queue Overflow");
         canIssue = false;
      } else if (uop->getMicroOp()->isLoad() && m_no_address_disambiguation && have_unresolved_store) {
         ROB_DEBUG_PRINTF ("  disambiguation, index = %ld\n", uop->getSequenceNumber());
         KANATA_PRINTF ("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2, "disambiguation failed");
         m_kanata_generated_in_this_region = true;
         canIssue = false;          // preceding store with unknown address
      }
      else if (uop->getMicroOp()->isStore() && !uop->getMicroOp()->isVector() && !store_queue.hasFreeSlot(now)) {
         ROB_DEBUG_PRINTF ("seqId=%ld, Scalar Store Queue overflow\n", uop->getSequenceNumber());
         canIssue = false;
      }
      else
         canIssue = true;           // issue!

      // (2026-11-14) delayed allocation: issue 可能になった時点でベクトル物理レジスタを確保。取れなければ見送り。
      if (canIssue && m_vec_alloc_at_issue && !vregTryAllocAtIssue(i)) {
         canIssue = false;
      }


      if (uop->isInLPIQ()) {
         LOG_ASSERT_ERROR (m_lpiq_fifo.size() > 0, "Uop=%ld has commit dependency, but fifo is empty", uop->getSequenceNumber());
         if (canIssue &&
             (uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESOLVED ||
              uop->getCommitDependency() == DynamicMicroOp::lpiq_t::CHAIN) &&
             uop->getSequenceNumber() == m_lpiq_fifo.front()) {
            uop->removeCommitDependency();
            uop->unsetLPIQ();
            m_lpiq_fifo.pop_front();

         } else {
            canIssue = false;
         }
      }

      if (!canIssue && !uop->getMicroOp()->isVector()) {
         // スカラ命令で命令発行が止まると、それ以降のベクトル命令は発行してはいけない
         vector_someone_cant_be_issued = dyn_vector_inorder;
      }

      bool scalar_lsu_fence = uop->getMicroOp()->isScalarMem() && lsu_inorder && ((m_latest_vecmem_commit_time > now) ||
                                                                                  inhead_vecmem_existed);
      bool v_to_s_block = (v_to_s_fence && inhead_vector_existed && !uop->getMicroOp()->isVector()) || scalar_lsu_fence;

      if (uop->getMicroOp()->isVecMem()) {
         if (!uop->getMicroOp()->canVecSquash()) {
            // Gather/Scatter命令の場合：キャッシュラインマージ操作が入る

            if (uop->getMicroOp()->isVecStore() &&
                        m_vec_store_inorder && vector_store_someone_cant_be_issued) {
               // m_vec_store_inorderが有効だと、ベクトルストアはインオーダで実行されなければならい
               canIssue = false;
            }

            if (canIssue) {

               IntPtr cache_line = uop->getAddress().address & ~(l1d_block_size-1);
               IntPtr banked_cache_line = cache_line & ~(l1d_block_size * m_bank_info.size() - 1);
               IntPtr bank_index = (cache_line ^ banked_cache_line) / l1d_block_size;

               if (m_bank_info[bank_index] == 0) {           // first bank acces
                  if (enable_gatherscatter_log) {
                     fprintf (stderr, "%ld %s cacheline bank initiated %08lx with %08lx. bank=%ld. CanIssue = %d\n",
                              uop->getSequenceNumber(),
                              uop->getMicroOp()->toShortString().c_str(),
                              uop->getAddress().address, m_bank_info[bank_index], bank_index, canIssue);
                  }
                  m_bank_info[bank_index] = banked_cache_line;
               } else if (m_bank_info[bank_index] == banked_cache_line) {
                  // Same Bank Access and Can be Merge:
                  uop->setMemAccessMerge();
                  if (enable_gatherscatter_log) {
                     fprintf (stderr, "%ld %s cacheline bank can be access %08lx with %08lx. bank=%ld, CanIssue = %d\n",
                              uop->getSequenceNumber(),
                              uop->getMicroOp()->toShortString().c_str(),
                              uop->getAddress().address, m_bank_info[bank_index], bank_index, canIssue);
                  }
               } else {
                  canIssue = false;
                  if (enable_gatherscatter_log) {
                     fprintf (stderr, "%ld %s cacheline bank conflict %08lx with %08lx, bank=%ld, CanIssue = %d\n",
                              uop->getSequenceNumber(),
                              uop->getMicroOp()->toShortString().c_str(),
                              uop->getAddress().address, m_bank_info[bank_index], bank_index, canIssue);
                  }
               }

               m_bank_info[bank_index] = banked_cache_line;
            }
         } else {
            // Gather Scatter 以外の命令
            if (uop->getMicroOp()->isVector() && dyn_vector_inorder && vector_someone_cant_be_issued) {
               // vector_someone_cant_be_issuedが立っていると、スカラ命令によってベクトル命令の発行は禁止される
               // ベクトル命令は発行してはならない
               // (2026-07-11) canIssue==true(ready+資源空き)なのに in-order で潰された = lost OoO
               if (canIssue && uop->isFirst() && !entry->lost_ooo_counted) {
                  m_vec_inorder_lost_ooo++; entry->lost_ooo_counted = true;
                  if (num_issued < dispatchWidth) m_lost_ooo_free_slot++; else m_lost_ooo_full_slot++;
               }
               canIssue = false;
            }
            if (uop->getMicroOp()->isVecStore() &&
                        m_vec_store_inorder && vector_store_someone_cant_be_issued) {
               // m_vec_store_inorderが有効だと、ベクトルストアはインオーダで実行されなければならい
               canIssue = false;
            }
         }
      } else if (uop->getMicroOp()->isVector() && dyn_vector_inorder && vector_someone_cant_be_issued) {
         // vector_someone_cant_be_issuedが立っていると、スカラ命令によってベクトル命令の発行は禁止される
         // ベクトル命令は発行してはならない
         // (2026-07-11) canIssue==true(ready+資源空き)なのに in-order で潰された = lost OoO
         if (canIssue && uop->isFirst() && !entry->lost_ooo_counted) {
            m_vec_inorder_lost_ooo++; entry->lost_ooo_counted = true;
            if (num_issued < dispatchWidth) m_lost_ooo_free_slot++; else m_lost_ooo_full_slot++;
         }
         KANATA_PRINTF ("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2, "Vector inorder, wait");
         m_kanata_generated_in_this_region = true;
         canIssue = false;
      }

      // Vector to Scalar, Fence mode, Scalar can't continue to isssue.
      inhead_vector_existed |= uop->getMicroOp()->isVector();

      if (v_to_s_block) {
         ROB_DEBUG_PRINTF ("%ld was stopped by Vector to Scalar Fence. PC=%08lx, %s\n",
                           uop->getSequenceNumber(),
                           uop->getAddress().address,
                           uop->getMicroOp()->toShortString().c_str());
         canIssue = false;
         v_to_s_fenced = true;
      }

      // (2026-11-01 #96) ordered_strict: ordered set とベクトルストアは、より古い未発行の uop がなくなるまで発行しない
      if (canIssue && m_cfg_ordered_strict > 0 && uop->getMicroOp()->isVector()
          && (dyn_vector_inorder || uop->getMicroOp()->isVecStore()) && !entry->war_renamed
          && (vector_someone_wait_issue || (m_cfg_ordered_strict >= 2 && scalar_someone_wait_issue))) {
         canIssue = false;
      }

      // canIssue already marks issue ports as in use, so do this one last
      if (canIssue && m_rob_contention && ! m_rob_contention->tryIssue(*uop)) {
         // if (entry->kanata_registered) {
         //    KANATA_PRINTF ("L\t%ld\t%d\t%s\n", entry->global_sequence_id, 2, "Issue Port, full");
         // }
         canIssue = false;          // blocked by structural hazard
      }

      // 統計情報取得
      if (uop->getMicroOp()->isVector()) {
         // Vector Instructions
         if (canIssue) {
            if (vector_someone_wait_issue) {
               vector_overtake_vector_issue_count ++;
            }
            if (scalar_someone_wait_issue) {
               vector_overtake_scalar_issue_count++;
            }
            if (vector_someone_wait_issue || scalar_someone_wait_issue) {
               vec_ooo_issue_count ++;
            }
         } else if (!uop->isVirtuallyIssued()) {
            vector_someone_wait_issue = true;
            if (uop->getMicroOp()->isVecLoad()) vload_someone_wait_issue = true;
         }
      } else {
         // Scalar Instructions
         if (canIssue) {
            if (vector_someone_wait_issue) {
               scalar_overtake_vector_issue_count ++;
            }
            if (scalar_someone_wait_issue) {
               scalar_overtake_scalar_issue_count++;
            }
            if (vector_someone_wait_issue || scalar_someone_wait_issue) {
               scalar_ooo_issue_count++;
            }
         } else {
            scalar_someone_wait_issue = true;
         }
      }

      if (!canIssue && !uop->isVirtuallyIssued()) {   // (2026-11-01 #96) 未発行 uop が読むベクトルレジスタを記録 (WAR 検出用)
         for (uint32_t si = 0; si < uop->getMicroOp()->getSourceRegistersLength(); si++) {
            const dl::Decoder::decoder_reg sr = uop->getMicroOp()->getSourceRegister(si);
            if (sr >= 64 && sr < 96) wait_vsrc_mask |= 1u << (sr - 64);
         }
      }

      bool done_preload = false;

      // If Vector and can't be issued, try to preload
      if (uop->isInLPIQ() &&
          m_vec_reserve_policy == vec_reserve_policy_t::VecReserveWhenFull &&
          m_vec_preload &&
          uop->getMicroOp()->isVecMem() && /* uop->getMicroOp()->isLoad() && */
          !uop->isPreloadDone()) {
         if (/* entry->addressReady > now */entry->uop->getDependenciesLength() == 0 && m_rob_contention->tryPreload()) {
            // Pipeline available
            preloadInstruction (i);
            done_preload = true;
         }
      }

      if (canIssue && !done_preload) {
         if (uop->getMicroOp()->isVecLoad()) {
            m_VtoS_RdRequests ++;
         } else if (uop->getMicroOp()->isVecStore()) {
            m_VtoS_WrRequests ++;
         }
      }

      if (canIssue)
      {
         num_issued++;
         if (entry->vinf_cls >= 0 && (entry->vinf_cls % 3 == 1 || entry->vinf_cls / 3 == 1)) {
            // (2026-11-01 #96) ordered set (ベクトル宛先あり) とベクトルストアの追い越しの内訳
            const int t = (entry->vinf_cls / 3 == 1) ? 1 : 0;
            ++m_oovt_iss[t];
            if (vector_someone_wait_issue) ++m_oovt_v[t];
            if (vector_someone_wait_issue || scalar_someone_wait_issue) ++m_oovt_any[t];
            if (vload_someone_wait_issue) ++m_oovt_vld[t];
            if (t == 0) {
               const dl::Decoder::decoder_reg d = uop->getMicroOp()->getDestinationRegister(0);
               if (d >= 64 && d < 96 && (wait_vsrc_mask >> (d - 64) & 1)) ++m_oovt_war;
            }
         }
         if (entry->vinf_cls >= 0) {   // (2026-10-31 #96 Q13) 先頭 uop の発行時に、より古い未発行 uop があったか
            const int k = entry->vinf_cls / 3, s = entry->vinf_cls % 3;
            ++m_vovt_iss[k][s];
            if (vector_someone_wait_issue) ++m_vovt_v[k][s];
            if (vector_someone_wait_issue || scalar_someone_wait_issue) ++m_vovt_any[k][s];
         }
         // (2026-07-16) ベクトルメモリパイプ混雑度(命令単位)。load と store は同じパイプを共有するので、
         //   前回の vec load/store 発行cycからの差を測り、vec load 発行時にヒストグラム化する。
         if (uop->getMicroOp()->isVecMem() && uop->isFirst()) {
            UInt64 cyc = now.getCycleCount();
            UInt64 gap = (m_last_vecmem_issue_cyc == 0) ? 0 : (cyc - m_last_vecmem_issue_cyc);
            m_last_vecmem_issue_cyc = cyc;
            if (uop->getMicroOp()->isVecLoad()) {   // 隙間ヒストは taint 候補の load のみ計上
               if      (gap <= 2)  m_vld_gap_le2++;
               else if (gap <= 8)  m_vld_gap_3to8++;
               else if (gap <= 20) m_vld_gap_9to20++;
               else if (gap <= 50) m_vld_gap_21to50++;
               else                m_vld_gap_gt50++;
               // (2026-07-16) pipe-gap 機構(アウトカム連動フィードバック):
               //   in-order(reserve)ロード: 大隙間直後 → OoO で埋める価値あり(+1)/ 密 → 不要(−1)。
               //   OoO 済み(非reserve)ロード: 隙間が埋まった → OoO 成功、継続(+1)/
               //     まだ大隙間 → OoO でも解決不能(compute 律速等)→ in-order に戻す(−1)。
               //   → OoO 化で符号を反転。これにより「前倒しで隙間が縮む→−1 で in-order に戻る」自己消去
               //     振動を、「埋まったら継続 / 埋まらなければ撤退」という正しい意味に置き換える。
               //   (2026-07-17 実験)OoO 済みの効果判定を「閾値以下か(絶対)」でなく
               //   「前回の隙間より小さくなったか(相対)」で行う版。改善している=OoO が効いている(+1)、
               //   改善していない=頭打ち/解決不能(−1)。in-order 側の検出は従来どおり絶対閾値。
               // (2026-07-19) selective-inorder 機構: 「ポート idle gap ≥ 閾値」かつ「ready なのに InO で
               //   blocked ≥ 閾値(now − entry->ready)」を満たす in-order vec load PC を +1 学習。
               //   ready-blocked 条件で axpy の「自分が遅くてポートが空く(ready 遅い)」を除外。
               // (2026-07-21) default_inorder_arith=true のときベクトル演算も学習対象に含める。
               //   vec-mem 命令は vec-mem ポート、vec-arith 命令は vec-arith ポートの空きを見る。
               if (m_cfg_default_inorder && uop->getMicroOp()->isVecLoad()) {
                  UInt64 lpc = uop->getMicroOp()->getInstruction()->getAddress();
                  UInt64 ready_cyc = SubsecondTime::divideRounded(entry->ready, now.getPeriod());
                  UInt64 blocked = (cyc > ready_cyc) ? (cyc - ready_cyc) : 0;
                  // 真のアイドル gap = 前命令 last-uop の占有終了(m_vecmem_port_free_cyc)から現在まで。
                  //   1命令が複数 uop で OCC ずつポートを占有する事実を反映(isFirst-only の gap では
                  //   axpy の「前命令の残り uop で埋まっている 8cyc」を誤ってアイドル扱いしていた)。
                  UInt64 true_idle = (cyc > m_vecmem_port_free_cyc) ? (cyc - m_vecmem_port_free_cyc) : 0;
                  bool big_gap = (true_idle >= (UInt64)m_dino_idle_thresh);
                  bool blocked_long = (blocked >= (UInt64)m_dino_blocked_thresh);
                  if (uop->isReserveInst()) {
                     // (2026-07-19 改)密(gap 無し=すでに vec-mem レーン連続稼働=重なって実行できている)は
                     //   罰さず中立(0)。大 gap かつ ready-but-blocked-long(縮約待ちで止められた独立ロード)のみ +1。
                     //   → coord1 は 49% の大 gap で +1 を積み上げ taint に到達(密 51% で相殺されない)。
                     // (2026-07-30) util_gate: ready-blocked の代わりに「両ポート未飽和」で gate。
                     //   axpy は mem 飽和で、jacobi は arith 飽和で抑止。sc は両方<閾値で発動。
                     if (m_cfg_util_gate) {
                        bool _sat = portsSaturated();
                        m_dbg_ps_tot++; if (_sat) m_dbg_ps_sat++;
                        // (2026-07-30) ready-blocked の代替: 「真のポート空き gap・未飽和」で登録。さらに
                        //   依存(RMT)登録除外: アドレス source が OoO 領域の産物(=index が in-flight ロード由来=
                        //   アドレス未 ready)なロードは登録しない。graph gather(sssp_road/cc_twitter)の過剰登録/
                        //   有害 OoO を、バースト窓に無関係な「readiness の構造的判定」で断つ。
                        bool _addr_not_ready = false;
                        if (m_cfg_dep_exclude_reg) {
                           for (uint32_t si = 0; si < uop->getMicroOp()->getSourceRegistersLength(); si++) {
                              dl::Decoder::decoder_reg sr = uop->getMicroOp()->getSourceRegister(si);
                              if (Sim()->getDecoder()->is_reg_vector(sr) && registerDependencies->hasOooDependency(sr)) { _addr_not_ready = true; break; }
                           }
                        }
                        if (big_gap && !_sat && m_last_mem_util_pct >= m_util_low && !_addr_not_ready) bumpDinoScore(lpc, +1);
                     } else {
                        if (big_gap && blocked_long) bumpDinoScore(lpc, +1);
                     }
                  }
                  // (2026-07-19 実験)OoO 済み(非reserve)は降格しない=no-op。一度 OoO 化したら InO に戻さない。
                  //   OoO が gap を埋める→big_gap 偽→降格 の自己消去振動を回避。reserve 側の true-idle 判定のみで
                  //   taint の可否が決まる(axpy は密で +2 到達せず / streamcluster は真のアイドルで到達し固定)。
               }
            }
            // (2026-07-19) 全 vec-mem uop でポート解放時刻を進める(isFirst→isLast の各 uop が OCC 占有)。
            //   これにより次命令 first-uop の true_idle が「前命令の全 uop 占有終了からの真の空き」になる。
            if (m_cfg_default_inorder && uop->getMicroOp()->isVecMem()) {
               m_vecmem_port_free_cyc = now.getCycleCount() + (UInt64)m_portbusy_occ;
               // (2026-07-30) util_gate 用: busy は自前近似でなく実占有モデル(rob_contention)から取る。
               //   命令単位でなく uop 単位の正しいポート busy。両ポート分を同期して window 更新。
               if (m_rob_contention) {
                  m_vecmem_busy_total   = m_rob_contention->getVecMemBusyCyc();
                  m_vecarith_busy_total = m_rob_contention->getVecArithBusyCyc();
               }
               updateUtilWindow(now.getCycleCount());
            }
         }

         // (2026-07-22) ベクトル演算の「ready & ポート空き」学習(ポリシーA)。
         //   vec load と同条件だが参照は vec-arith ポート。閾値到達で _dino_trigger 経由
         //   trigger table に載る(arith_keep_ooo は使わない)。既定 OFF(default_inorder_arith)。
         // (2026-07-30) vec-arith の busy 追跡は arith トリガの有無に依らず default_inorder なら常時行う
         //   (util_gate が arith 飽和を検出するのに必要。トリガ登録だけ m_cfg_dino_arith で gate)。
         if (m_cfg_default_inorder && uop->isFirst() &&
             uop->getMicroOp()->isVector() && !uop->getMicroOp()->isVecMem()) {
            UInt64 acyc = now.getCycleCount();
            UInt64 aready = SubsecondTime::divideRounded(entry->ready, now.getPeriod());
            UInt64 ablocked = (acyc > aready) ? (acyc - aready) : 0;
            UInt64 aidle = (acyc > m_vecarith_port_free_cyc) ? (acyc - m_vecarith_port_free_cyc) : 0;
            // (2026-07-30) util_gate: arith も ready-blocked の代わりに「両ポート未飽和」で gate。
            //   飽和時は -1 で能動降格(load 側と同様、漏れ昇格の固着を防ぐ)。
            if (m_cfg_dino_arith &&
                uop->isReserveInst() &&
                aidle >= (UInt64)m_dino_idle_thresh) {
               UInt64 apc = uop->getMicroOp()->getInstruction()->getAddress();
               if (m_cfg_util_gate) {
                  // ready-blocked 代替: 未飽和で登録。依存(未ready)登録除外も適用(source が OoO 依存なら登録しない)。
                  bool _asrc_not_ready = false;
                  if (m_cfg_dep_exclude_reg) {
                     for (uint32_t si = 0; si < uop->getMicroOp()->getSourceRegistersLength(); si++) {
                        dl::Decoder::decoder_reg sr = uop->getMicroOp()->getSourceRegister(si);
                        if (Sim()->getDecoder()->is_reg_vector(sr) && registerDependencies->hasOooDependency(sr)) { _asrc_not_ready = true; break; }
                     }
                  }
                  if (!portsSaturated() && m_last_arith_util_pct >= m_util_low && !_asrc_not_ready) bumpDinoScore(apc, +1);
               } else if (ablocked >= (UInt64)m_dino_blocked_thresh) {
                  bumpDinoScore(apc, +1);
               }
            }
            m_vecarith_port_free_cyc = acyc + (UInt64)m_vecarith_occ;
            // (2026-07-30) util_gate 用: 実占有モデル(rob_contention)から両ポート busy を同期し window 更新。
            if (m_rob_contention) {
               m_vecmem_busy_total   = m_rob_contention->getVecMemBusyCyc();
               m_vecarith_busy_total = m_rob_contention->getVecArithBusyCyc();
            }
            updateUtilWindow(acyc);
         }
         issueInstruction(i, next_event);

         // [DISAMBIG-HAZARD] At issue time of a load, compare when memory
         // deps resolved vs when register deps resolved. If the memory side
         // was strictly later, the load was held back solely by memory deps
         // -- i.e. a speculatively-issued load would have caused a
         // memory-disambiguation flush in a real OoO core that does not
         // pre-know addresses (which Sniper's SIFT trace does).
         // [DISAMBIG-HAZARD] Only count when *both* sides have actually been
         // populated. regReadyMax stays Zero for loads with no register
         // dependency, in which case "memReadyMax - regReadyMax" would be the
         // absolute clock time, not a meaningful gap. Requiring both > Zero
         // restricts the metric to loads that had register deps AND memory
         // deps where the memory side was strictly later -- i.e. the case we
         // actually want.
         if (uop->getMicroOp()->isLoad() &&
             entry->memReadyMax > entry->regReadyMax &&
             entry->regReadyMax > SubsecondTime::Zero())
         {
            m_mem_disambig_hazard_count++;
            SubsecondTime gain = entry->memReadyMax - entry->regReadyMax;
            m_mem_disambig_hazard_cycles_gain += gain;
            const bool is_vec = uop->getMicroOp()->isVector();
            if (is_vec)
               m_mem_disambig_hazard_vec_count++;

            const uint64_t load_pc  = uop->getMicroOp()->getInstruction()->getAddress();
            const uint64_t store_pc = entry->lastMemDepStorePc;
            const uint64_t addr     = entry->lastMemDepAddr;
            auto &slot = m_disambig_hazard_map[{load_pc, store_pc}];
            if (slot.count == 0) {
               slot.sample_addr = addr;
               slot.is_vector   = is_vec;
               slot.cycles_gain = SubsecondTime::Zero();
            }
            slot.count++;
            slot.cycles_gain += gain;
         }

         // Calculate memory-level parallelism (MLP) for long-latency loads (but ignore overlapped misses)
         if (uop->getMicroOp()->isLoad() && uop->isLongLatencyLoad() && uop->getDCacheHitWhere() != HitWhere::L1_OWN)
         {
            if (m_lastAccountedMemoryCycle < now) m_lastAccountedMemoryCycle = now;

            SubsecondTime done = std::max( now.getElapsedTime(), entry->done );
            // Ins will be outstanding for until it is done. By account beforehand I don't need to
            // worry about fast-forwarding simulations
            m_outstandingLongLatencyInsns += (done - now);

            // Only account for the cycles that have not yet been accounted for by other long
            // latency misses (don't account cycles twice).
            if ( done > m_lastAccountedMemoryCycle )
            {
               m_outstandingLongLatencyCycles += done - m_lastAccountedMemoryCycle;
               m_lastAccountedMemoryCycle = done;
            }

            #ifdef ASSERT_SKIP
            LOG_ASSERT_ERROR( m_outstandingLongLatencyInsns >= m_outstandingLongLatencyCycles, "MLP calculation is wrong: MLP cannot be < 1!"  );
            #endif
         }

         if (uop->getMicroOp()->isStore() && uop->getMicroOp()->isVector()) {
            for(uint64_t younger_index = i + 1; younger_index < m_num_in_rob; younger_index++) {
               RobEntry *younger_entry = &rob.at(younger_index);
               DynamicMicroOp *younger_uop = younger_entry->uop;
               if (!younger_uop->getMicroOp()->isVector() && younger_uop->getMicroOp()->isLoad()) {
                  uint64_t uop_issue_time = SubsecondTime::divideRounded(now, m_core->getDvfsDomain()->getPeriod());
                  uint64_t younger_uop_issue_time = SubsecondTime::divideRounded(younger_entry->issued, m_core->getDvfsDomain()->getPeriod());

                  if (m_enable_ooo_check) {
                     fprintf(stderr, "OoO region check start : %ld(%s):%08lx:%ld <--> %ld(%s):%08lx:%ld : ",
                                    uop->getSequenceNumber(),
                                    uop->getMicroOp()->toShortString().c_str(),
                                    uop->getAddress().address,
                                    uop_issue_time,
                                    younger_uop->getSequenceNumber(),
                                    younger_uop->getMicroOp()->toShortString().c_str(),
                                    younger_uop->getAddress().address,
                                    younger_uop_issue_time);
                  }

                  if (younger_entry->issued <= now &&
                      (younger_uop->getAddress().address & ~(m_ooo_check_region-1)) == (uop->getAddress().address & ~(m_ooo_check_region-1))) {
                     m_ooo_region_count ++;
                     if (m_enable_ooo_check) {
                        fprintf(stderr, "detected\n");
                     }
                  } else {
                     if (m_enable_ooo_check) {
                        fprintf(stderr, "\n");
                     }
                  }
               }
            }
         }

         if (uop->getMicroOp()->isVector() && uop->isReserveInst() && uop->isFirst()) {
            m_inst_vec_reserve_count++;
         }

         #ifdef ASSERT_SKIP
            LOG_ASSERT_ERROR(will_skip == false, "Cycle would have been skipped but stuff happened");
         #endif
      }
      else
      {
         head_of_queue = false;     // Subsequent instructions are not at the head of the ROB

         if (uop->getMicroOp()->isVector() && dyn_vector_inorder && !uop->isVirtuallyIssued()) {
            // 後続のベクトル命令が発行されていない場合
            vector_someone_cant_be_issued = true; // Vector can't continue
         }

         if (uop->getMicroOp()->isVector() &&
             m_vec_store_inorder && !uop->isVirtuallyIssued()) {
            vector_store_someone_cant_be_issued = true; // Vector store can't continue
         }

         if (uop->getMicroOp()->isStore() && entry->addressReady > now)
            have_unresolved_store = true;

         if (dyn_inorder || v_to_s_fenced)
            // In-order: only issue from head of the ROB
            break;
      }

      if (canIssue && uop->getMicroOp()->isVector() &&
          uop->getMicroOp()->UopIdx() == 0) {
        uop->setVirtuallyIssued();
        for (uint64_t j = i+1; j < m_num_in_rob; ++j) {
          RobEntry *subseq_entry = &rob.at(j);
          DynamicMicroOp *subseq_uop = subseq_entry->uop;

          if (subseq_uop->getMicroOp()->getInstruction()->getAddress() ==
              uop->getMicroOp()->getInstruction()->getAddress()) {
            subseq_uop->setVirtuallyIssued();
          } else {
            break;
          }
        }
      }

      if (m_rob_contention)
      {
         if (m_rob_contention->noMore())
            break;
      }
      else
      {
         if (num_issued == dispatchWidth)
            break;
      }
   }

   return next_event;
}

SubsecondTime RobTimer::doCommit(uint64_t& instructionsExecuted)
{
   uint64_t num_committed = 0;
   static bool cycle_activated = false;

   while(rob.size() && (rob.front().done <= now))
   {
      RobEntry *entry = &rob.front();

      if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         std::cout<<"COMMIT   " << "(" << entry->uop->getSequenceNumber() << ") " <<
               entry->uop->getMicroOp()->toShortString()<< "(uop = " << entry->uop->getSequenceNumber() << ")" << std::endl;
      }

      // Send instructions to loop tracer, in-order, once we know their issue time
      InstructionTracer::uop_times_t times = {
         entry->dispatched,
         entry->issued,
         entry->done,
         now
      };
      m_core->getPerformanceModel()->traceInstruction(entry->uop, &times);

      if (entry->uop->isLast())
         instructionsExecuted++;
      if (entry->uop->isLast()) {
         ++m_committed_instructions;
         if (m_stop_icount > 0 && m_committed_instructions >= m_stop_icount) {
            LOG_PRINT("[ROB_TIMER] stop_icount reached: %lu", m_committed_instructions);
            Simulator::release();
            exit(0);
         }
      }

      if (entry->uop->getSequenceNumber() != 0 && entry->uop->getSequenceNumber() % 10000 == 0) {
         fprintf (stderr, "inst exec %ld (now = %ld cycle)\n", entry->uop->getSequenceNumber(), now.getCycleCount());
         // m_priority_manager->dumpPriorityMap();
      }
      m_last_committed_time = now;

      Instruction *inst = entry->uop->getMicroOp()->getInstruction();
      if (((m_get_konata_whole && m_enable_kanata && !m_active_kanata_gen) ||
          (cycle_activated &&
          inst->getDisassembly().find("add            zero, zero, ra") != std::string::npos)) &&
          m_konata_count < m_konata_count_max) {

         m_active_o3_gen     = m_enable_o3;
         m_active_kanata_gen = m_enable_kanata;

         std::cout << "KonataStart " << std::dec << SubsecondTime::divideRounded(now, now.getPeriod()) << " "
                   << std::hex << entry->uop->getMicroOp()->getInstruction()->getAddress() << " "
                   << entry->uop->getMicroOp()->getInstruction()->getDisassembly() << '\n';
      }
      if (cycle_activated &&
          inst->getDisassembly().find("add            zero, zero, sp") != std::string::npos) {
        m_active_o3_gen = false;
        m_active_kanata_gen = false;
        std::cout << "KonataStop " << std::dec << SubsecondTime::divideRounded(now, now.getPeriod()) << " "
                  << std::hex << entry->uop->getMicroOp()->getInstruction()->getAddress() << " "
                  << entry->uop->getMicroOp()->getInstruction()->getDisassembly() << '\n';
      }
      if (m_active_o3_gen &&
          m_konata_count >= m_konata_count_max) {
        m_active_o3_gen = false;
      }
      if (m_active_kanata_gen &&
          m_konata_count >= m_konata_count_max) {
         std::cout << "Kanata stop to generate : exceeded " << std::dec << m_konata_count_max << " count.\n";
         m_active_kanata_gen = false;
      }

      if (m_active_kanata_gen) {
        m_konata_count ++;
      }

      if (inst->getDisassembly().find("cycle") != std::string::npos) {
        cycle_activated = true;
      } else {
        cycle_activated = false;
      }

      if (m_active_o3_gen) {

        uint64_t cycle_fetch    = SubsecondTime::divideRounded(entry->fetch,      m_core->getDvfsDomain()->getPeriod());
        uint64_t cycle_dispatch = SubsecondTime::divideRounded(entry->dispatched, m_core->getDvfsDomain()->getPeriod());
        uint64_t cycle_issue    = SubsecondTime::divideRounded(entry->issued,     m_core->getDvfsDomain()->getPeriod());
        uint64_t cycle_done     = SubsecondTime::divideRounded(entry->done,       m_core->getDvfsDomain()->getPeriod());
        uint64_t cycle_commit   = SubsecondTime::divideRounded(times.commit,      m_core->getDvfsDomain()->getPeriod());

        cycle_fetch = cycle_fetch == 0 ? 4 : cycle_fetch;
        Instruction *inst = entry->uop->getMicroOp()->getInstruction();
        fprintf (m_core->getO3Fp(), "O3PipeView:fetch:%ld:0x%08lx:0:%ld:%s\n",
                 (cycle_fetch-3)*500,
                 (uint64_t)inst->getAddress(),
                 entry->uop->getSequenceNumber(),
                 inst->getDisassembly().c_str());
        fprintf (m_core->getO3Fp(), "O3PipeView:decode:%ld\n",                (cycle_dispatch-2)*500);
        fprintf (m_core->getO3Fp(), "O3PipeView:rename:%ld\n",                (cycle_dispatch-1)*500);
        fprintf (m_core->getO3Fp(), "O3PipeView:dispatch:%ld\n",              (cycle_dispatch  )*500);
        fprintf (m_core->getO3Fp(), "O3PipeView:issue:%ld\n",                 (cycle_issue     )*500);
        fprintf (m_core->getO3Fp(), "O3PipeView:complete:%ld\n",              (cycle_done      )*500);
        fprintf (m_core->getO3Fp(), "O3PipeView:retire:%ld:store:0\n",        (cycle_commit    )*500);
      }

      if (!entry->uop->getMicroOp()->isVector() && entry->uop->getMicroOp()->isLoad()) {
         scalar_load_queue++;
      }
      if (!entry->uop->getMicroOp()->isVector() && entry->uop->getMicroOp()->isStore()) {
         scalar_store_queue++;
      }
      if (is_vldq_release(entry->uop)) {
         vec_load_queue++;
         if (m_cfg_bloom_filter)
            vldqStatsRelease(entry->uop);   // (2026-10-30 #95)
         // fprintf(stderr, "vec_load_queue increase: idx=%ld VLDQ=%ld %d %s\n",
         //          entry->uop->getSequenceNumber(), vec_load_queue, entry->uop->isFirst(),
         //          entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
      }
      if (!m_vec_store_inorder && entry->uop->getMicroOp()->isVecStore() && entry->uop->isLast()) {
         // BUGFIX: commit should release the slots consumed by dispatch.
         // Symmetric counterpart of the -= at line 1106. Original code used
         // "+= m_vlen/16" (=64) and "+= m_vlen/64" (=16) at dispatch which
         // never net-decremented and eventually wrapped UINT64_MAX -> 15,
         // tripping checkFrontendStall (line 1383, vec_store_queue < 16).
         vec_store_queue += m_vlen/64;
      }

      if (m_vlife_fp) vlifeTrace(entry);
      if (!(m_vec_reuse && vreuseCommit(entry)))
         releaseRegister (entry);

      if (entry->kanata_registered) {
         KANATA_PRINTF ("E\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "Cm");
         KANATA_PRINTF ("R\t%ld\t%ld\t%d\n", entry->global_sequence_id, entry->uop->getSequenceNumber(), 0);
         m_kanata_generated_in_this_region = true;
      }

      if (entry->uop->isLast()) {
         m_num_in_rob_head--;
      }

      if (m_cfg_default_inorder && entry->tainted) {  // (2026-07-12) commit で in-flight tainted count を戻す
         m_inflight_tainted_count--;
      }

      if (entry->war_renamed && entry->uop->isFirst())   // (2026-11-01 #96 案b) 追加確保した物理レジスタを返す
         m_reg_manager->ReleaseExtraVecRegister();

      if (entry->vinf_cls >= 0) {   // (2026-10-31 #96) in-flight 数を戻す
         vinfTick();
         const int s = entry->vinf_cls % 3;
         if (s < 2) --m_vinf_cur[s];
         --m_vinf_cur[2];
      }

      entry->free();
      rob.pop();
      m_num_in_rob--;


      #ifdef ASSERT_SKIP
         LOG_ASSERT_ERROR(will_skip == false, "Cycle would have been skipped but stuff happened");
      #endif

      ++num_committed;
      if (num_committed == commitWidth)
         break;
   }

   // 計装(2026-06-18): リタイアが「ROB先頭が未完(done>now)」で止まった真の犯人を記録。
   // commitWidth で止まった/rob空 の場合は除外(= retire は前進できている)。
   if (enable_reserve_log && rob.size() && num_committed < commitWidth && rob.front().done > now) {
      RobEntry *b = &rob.front();
      long dcyc = (long)SubsecondTime::divideRounded(b->done - now, m_core->getDvfsDomain()->getPeriod());
      int doneInf = (b->done == SubsecondTime::MaxTime()) ? 1 : 0;
      int issInf  = (b->issued == SubsecondTime::MaxTime()) ? 1 : 0;
      fprintf(stderr, "RETSTALL pc=%08lx vS=%d doneInf=%d issuedInf=%d vstq=%ld vstqmax=%ld committed=%lu\n",
              (unsigned long)b->uop->getMicroOp()->getInstruction()->getAddress(),
              (int)b->uop->getMicroOp()->isVecStore(), doneInf, issInf,
              (long)vec_store_queue, (long)vec_store_queue_max, (unsigned long)num_committed);
      (void)dcyc;
   }

   if (rob.size())
      return rob.front().done;
   else
      return SubsecondTime::MaxTime();
}

void RobTimer::execute(uint64_t& instructionsExecuted, SubsecondTime& latency)
{
   latency = SubsecondTime::Zero();
   instructionsExecuted = 0;
   SubsecondTime *cpiComponent = NULL;

   if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
      std::cout<<std::endl;
      std::cout<<"Running cycles "<< std::dec << SubsecondTime::divideRounded(now, now.getPeriod())<<std::endl;
   }

   if (m_kanata_generated_in_this_region && m_last_kanata_time != now) {
      KANATA_PRINTF("C\t%ld\t// %ld\n",
                    SubsecondTime::divideRounded(now - m_last_kanata_time,
                                                 now.getPeriod()),
                    now.getCycleCount());
      m_last_kanata_time = now;
      m_kanata_generated_in_this_region = false;
   }

   if (m_roi_started) {
     std::cout << "CycleTrace " << std::dec << SubsecondTime::divideRounded(now, now.getPeriod()) << '\n';
     m_roi_started = false;
   }

   // If frontend not stalled
   if (frontend_stalled_until <= now)
   {
      if (rob.size() < std::min(m_num_in_rob + 2*dispatchWidth, windowSize))
      {
         // We don't have enough instructions to dispatch <dispatchWidth> new ones. Ask for more before doing anything this cycle.
         return;
      }
   }


   // Model dispatch, issue and commit stages
   // Decode stage is not modeled, assumes the decoders can keep up with (up to) dispatchWidth uops per cycle

   SubsecondTime next_dispatch = doDispatch(&cpiComponent);
   releaseLPIQ (); // LPIQの先頭でハザードが消えていれば，それはLPIQから取り出す．
   m_1st_issue_in_cycle = true;
   SubsecondTime next_issue    = doIssue();
   SubsecondTime next_commit   = doCommit(instructionsExecuted);

   for (unsigned int i = 0; i < rob.size(); ++i) {
      RobEntry *e = &rob.at(i);

      if (e->done == now) {
         //   投機が効いたか判定。delta>0(その間に独立命令が OoO 発行された)= 生産的 → 確信度 +1。
         //   delta==0(AXPY 型: 重ねる仕事なし)= 非生産的 → −1。下限で当該 PC を blacklist 化。

         if (!e->kanata_registered) {
            DynamicMicroOp *uop = e->uop;
            e->global_sequence_id = m_core->getGlobalSequenceIdAndInc();
            KANATA_PRINTF("I\t%ld\t%d\t%d\n", e->global_sequence_id, 0, 0);
            KANATA_PRINTF(
                "L\t%ld\t%d\t%08lx:%s\n", e->global_sequence_id, 0,
                uop->getMicroOp()->getInstruction()->getAddress(),
                uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
            m_kanata_generated_in_this_region = true;
         } else {
            KANATA_PRINTF("E\t%ld\t%d\t%s\n", e->global_sequence_id, 0, "X");
            KANATA_PRINTF("S\t%ld\t%d\t%s\n", e->global_sequence_id, 0, "Cm");
            m_kanata_generated_in_this_region = true;
         }
         m_konata_count++;
      }
   }

   if (true) {
      #ifdef ASSERT_SKIP
         if (! will_skip)
         {
      #endif
           printRob(enable_rob_debug_seqnumber || ((enable_rob_timer_log || m_show_rob) && now.getCycleCount() >= rob_start_cycle));
      #ifdef ASSERT_SKIP
         }
      #endif
   }

   m_reg_manager->UpdateRegisterStats();

   if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
      std::cout << "Next event: D(" << SubsecondTime::divideRounded(next_dispatch, now.getPeriod())
                << ") I(" << SubsecondTime::divideRounded(next_issue, now.getPeriod())
                << ") C(" <<SubsecondTime::divideRounded(next_commit, now.getPeriod())
                << ")"<<std::endl;
   }
   SubsecondTime next_event = std::min(next_dispatch, std::min(next_issue, next_commit));
   SubsecondTime skip;
   if (next_event != SubsecondTime::MaxTime() && next_event > now + 1ul)
   {
      if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         std::cout<<"++ Skip "<<SubsecondTime::divideRounded(next_event - now, now.getPeriod())<<std::endl;
      }
      will_skip = true;
      skip = next_event - now;
   }
   else
   {
      will_skip = false;
      skip = now.getPeriod();
   }

   // プリフェッチの可否は毎サイクルチェックする
   HitWhere::where_t result = m_core->doPrefetch (now.getElapsedTime(), Core::NONE, Core::READ_VEC);
   if (result == HitWhere::L1_OWN) {
      will_skip = false;
      skip = now.getPeriod();
   }

   // プリフェッチのKanata用トレースの出力
   if (m_enable_kanata) {
      // fprintf (stderr, "prefetch_arrive_list = %ld\n", m_core->prefetch_arrive_list.size());
      for (auto it = m_core->prefetch_arrive_list.begin(); it != m_core->prefetch_arrive_list.end();) {
         // UInt64 global_id = it->first;
         UInt64 cycle     = it->second;
         // KANATA_PRINTF ("  // %ld %ld\n", now.getElapsedTime().getNS(), cycle);
         if (now.getElapsedTime().getNS() > cycle) {
            // KANATA_PRINTF ("E\t%ld\t%d\tP\n", global_id, 0);
            // KANATA_PRINTF ("R\t%ld\t%d\t0\n", global_id, 0);
            it = m_core->prefetch_arrive_list.erase(it);
         } else {
            it++;
         }
      }
   }

   #ifdef ASSERT_SKIP
      now += now.getPeriod();
      latency += now.getPeriod();
      if (will_skip)
         time_skipped += now.getPeriod();
   #else
      now += skip;
      latency += skip;
      if (skip > now.getPeriod())
         time_skipped += skip - now.getPeriod();
   #endif

   if (m_mlp_histogram)
      countOutstandingMemop(skip);

   LOG_ASSERT_ERROR(cpiComponent != NULL, "We expected cpiComponent to be set by doDispatch, but it wasn't");
   *cpiComponent += latency;

   m_frontstall[m_frontstall_idx] += latency;
}

void RobTimer::countOutstandingMemop(SubsecondTime time)
{
   UInt64 counts[HitWhere::NUM_HITWHERES] = {0}, total = 0;

   for(unsigned int i = 0; i < m_num_in_rob; ++i)
   {
      RobEntry *e = &rob.at(i);
      if (e->done != SubsecondTime::MaxTime() && e->done > now && e->uop->getMicroOp()->isLoad())
      {
         ++counts[e->uop->getDCacheHitWhere()];
         ++total;
      }
   }

   for(unsigned int h = 0; h < HitWhere::NUM_HITWHERES; ++h)
      if (counts[h] > 0)
         m_outstandingLoads[h][counts[h] >= MAX_OUTSTANDING ? MAX_OUTSTANDING-1 : counts[h]] += time;
   if (total > 0)
      m_outstandingLoadsAll[total >= MAX_OUTSTANDING ? MAX_OUTSTANDING-1 : total] += time;
}


#define DEBUG_COUT_IF(out,x) do { if (is_output) { out << x; } } while (0)

void RobTimer::printRob(bool is_output, bool enable_check)
{
   // printRob は毎サイクル呼ばれる。regression_mode の config 参照(文字列パスの
   // boost::split パース)を毎サイクル行うと高cycleベンチで支配的になる(perf で ~12%)。
   // regression_mode は静的設定なので初回だけ参照してキャッシュする。
   static const bool s_regression_mode =
       Sim()->getCfg()->getBoolArray("log/regression_mode", m_core->getId());
   if (s_regression_mode) {
      return;
   }

   DEBUG_COUT_IF (std::cout, "** ROB state @ "<<SubsecondTime::divideRounded(now, now.getPeriod())<<"  size("<<m_num_in_rob<<") size_head(" << m_num_in_rob_head <<") total("<<rob.size()<<")" << std::endl);
   if (frontend_stalled_until > now)
   {
      DEBUG_COUT_IF (std::cout, "   Front-end stalled");
      if (frontend_stalled_until != SubsecondTime::MaxTime())
         DEBUG_COUT_IF (std::cout, " until " << SubsecondTime::divideRounded(frontend_stalled_until, now.getPeriod()));
      if (in_icache_miss)
         DEBUG_COUT_IF (std::cout, ", in I-cache )miss");
      DEBUG_COUT_IF (std::cout, std::endl);
   }

   DEBUG_COUT_IF (std::cout, "   Int Regs  : "<< std::dec << m_reg_manager->getAllocIntRegister()    << std::endl);
   DEBUG_COUT_IF (std::cout, "   Float Regs: "<< std::dec << m_reg_manager->getAllocFloatRegister()  << std::endl);
   DEBUG_COUT_IF (std::cout, "   Vec Regs  : "<< std::dec << m_reg_manager->getAllocVectorRegister() << std::endl);
   if (m_vec_reserve_policy != VecReserveNone) {
      DEBUG_COUT_IF (std::cout, "     Low Priority  : "<< std::dec << m_reg_manager->getNonPriVectorRegisters() << std::endl);
   }
   DEBUG_COUT_IF (std::cout, "   LPIQ entries: "<< m_lpiq_fifo.size() << " ");
   if (m_lpiq_fifo.size() > 0) {
      DEBUG_COUT_IF (std::cout,  ", head=" << m_lpiq_fifo.front() << ", ");
      auto it = m_lpiq_fifo.begin();
      for (int i = 0; it != m_lpiq_fifo.end() && i < 16; it++, i++) {
         DEBUG_COUT_IF (std::cout, *it << " ");
      }
   }
   DEBUG_COUT_IF (std::cout,  "\n");

   DEBUG_COUT_IF (std::cout, "   RS entries: "<<m_rs_entries_used<<std::endl);
   DEBUG_COUT_IF (std::cout, "   Vec RS entries : " << m_vec_num_in_rs << ", max = " << m_vec_window_size << std::endl);
   DEBUG_COUT_IF (std::cout, "   Outstanding loads: "<<load_queue.getNumUsed(now)<<"  stores: "<<store_queue.getNumUsed(now)<<std::endl);
   DEBUG_COUT_IF (std::cout, "   VLDQ entries remained: "<< vec_load_queue << "  VSTQ entries remained: "<< vec_store_queue << std::endl);

   std::vector<PriorityManager::pri_entry_t> *priority_map = m_priority_manager->getPriorityMap();
   DEBUG_COUT_IF (std::cout, "   Priority Manager High   : ");
   for (auto it = priority_map->begin(); it != priority_map->end(); it++) {
      if (it->pr == PriorityManager::inst_priority_t::High) {
         DEBUG_COUT_IF (std::cout, std::hex << it->pc << ",");
      }
   }
   DEBUG_COUT_IF (std::cout, "\n");
   DEBUG_COUT_IF (std::cout, "   Priority Manager Reserve: ");
   for (auto it = priority_map->begin(); it != priority_map->end(); it++) {
      if (it->pr == PriorityManager::inst_priority_t::Reserve) {
         DEBUG_COUT_IF (std::cout, std::hex << it->pc << ",");
      }
   }
   DEBUG_COUT_IF (std::cout, "\n");

   LOG_ASSERT_ERROR(vec_store_queue <= vec_store_queue_max, "Vec Store Queue exceeded default value. %ld <= %ld",
                     vec_store_queue, vec_store_queue_max);

   size_t vecstore_count = 0;

   UInt64 vecreg_normal_alloc_count = 0;
   UInt64 vecreg_lowpri_alloc_count = 0;

   bool   normal_decided = false;
   bool   lowpri_decided = false;

   for(unsigned int i = 0; i < rob.size(); ++i)
   {
      RobEntry *e = &rob.at(i);

      DEBUG_COUT_IF (std::cout, "   ["<<std::setw(3)<<i<<"]  ");

      std::ostringstream state;

      dl::Decoder *dec = Sim()->getDecoder();
      if (/* i < m_num_in_rob && */
          !normal_decided &&
          e->uop->getMicroOp()->isVector() &&
          e->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
          dec->is_reg_vector(e->uop->getMicroOp()->getDestinationRegister(0))
      ) {
         if (!e->uop->getRegisterAllocated()) {
            DEBUG_COUT_IF (state, "    ");
         } else if (isUseNonpriVector (m_vec_reserve_policy)) {
            if (e->uop->getVecNormalAtAlloc()) {  // (A-fix) alloc 時の記録で計数(reserve状態の再評価でない)
               vecreg_normal_alloc_count++;
               DEBUG_COUT_IF (state, std::setw(3) << (vecreg_normal_alloc_count) << ' ');
               normal_decided = true;
            } else {
               DEBUG_COUT_IF (state, "    ");
            }
         } else if (m_vec_reserve_policy == VecReserveWhenFull) {
            if (!e->uop->isInLPIQ() ||
                (e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESOLVED)) {
               vecreg_normal_alloc_count++;
               DEBUG_COUT_IF (state, std::setw(3) << (vecreg_normal_alloc_count) << ' ');
               normal_decided = true;
            } else {
               DEBUG_COUT_IF (state, "    ");
            }
         } else {
            vecreg_normal_alloc_count++;
            DEBUG_COUT_IF (state, std::setw(3) << (vecreg_normal_alloc_count) << ' ');
            normal_decided = true;
         }
      } else {
         DEBUG_COUT_IF (state, "    ");
      }

      if (m_vec_reserve_policy == VecReserveParOOO || 
          m_vec_reserve_policy == VecReserveNWindow || 
          m_vec_reserve_policy == VecReserveFlow ||
          m_vec_reserve_policy == VecReserveStatic) {
         // Inorderの場合は，予約はカウントしない
      } else if (i < m_num_in_rob &&
          !lowpri_decided &&
          e->uop->getMicroOp()->isVector() &&
          e->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
          dec->is_reg_vector(e->uop->getMicroOp()->getDestinationRegister(0))
      ) {
         if (isUseNonpriVector (m_vec_reserve_policy)) {
            if (e->uop->isUseReserveRegisterGroup() &&
                (e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESOLVED ||
                 e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::CHAIN)) {
               // 予約のレジスタが渡されて、レジスタ待ちが解放されている(レジスタ保持中)
               ++vecreg_lowpri_alloc_count;
               DEBUG_COUT_IF (state, std::setw(3) << (vecreg_lowpri_alloc_count) << ' ');
            } else {
               DEBUG_COUT_IF (state, "    ");
            }
         }
         lowpri_decided = true;
      } else {
         DEBUG_COUT_IF (state, "    ");
      }

      if (e->uop->isLast()) {
         normal_decided = false;
         lowpri_decided = false;
      }

      // if (i < m_num_in_rob &&
      //     e->uop->getMicroOp()->isVector() &&
      //     e->uop->isFirst() &&
      //     e->uop->getMicroOp()->getDestinationRegistersLength() != 0 &&
      //     dec->is_reg_vector(e->uop->getMicroOp()->getDestinationRegister(0))) {
      //    if (e->uop->isInLPIQ() && e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESREG) {
      //       break_vecreg_normal_alloc_count = true;
      //    }
      // }

      if (i < m_num_in_rob && e->uop->getMicroOp()->isVector()) {
         if (e->uop->isStrongPriorityInst()) {
            DEBUG_COUT_IF (state, " P ");
         } else if (e->uop->isReserveInst()) {
            DEBUG_COUT_IF (state, " R ");
         } else {
            DEBUG_COUT_IF (state, " N ");  // Normal
         }
      } else {
         DEBUG_COUT_IF (state, "   ");
      }

      if (e->uop->getMicroOp()->isVector()) {
         if (e->uop->isInLPIQ() && e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESREG) {
            DEBUG_COUT_IF (state, "LPIQ(PR) ");
         } else if (e->uop->isInLPIQ() && e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::TRANSREG) {
            DEBUG_COUT_IF (state, "LPIQ(TR) ");
         } else if (e->uop->isInLPIQ() && e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESOLVED) {
            DEBUG_COUT_IF (state, "LPIQ(ok) ");
         } else if (e->uop->isInLPIQ() && e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::CHAIN) {
            DEBUG_COUT_IF (state, "LPIQ(--) ");
         } else if (e->uop->isInLPIQ() && e->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::SQ) {
            DEBUG_COUT_IF (state, "LPIQ(SQ) ");
         } else if (i >= m_num_in_rob) {
            DEBUG_COUT_IF (state, "PREROB    ");
         } else {
            DEBUG_COUT_IF (state, "          ");
         }
      } else {
         DEBUG_COUT_IF (state, "          ");
      }

      if (e->done != SubsecondTime::MaxTime()) {
         uint64_t cycles;
         if (e->done > now)
            cycles = SubsecondTime::divideRounded(e->done-now, now.getPeriod());
         else
            cycles = 0;
         DEBUG_COUT_IF (state, "DONE@+"<<cycles<<"  ");
      }
      else if (e->ready != SubsecondTime::MaxTime()) {
         uint64_t cycles;
         if (e->ready > now)
            cycles = SubsecondTime::divideRounded(e->ready-now, now.getPeriod());
         else
            cycles = 0;
         DEBUG_COUT_IF (state, "READY@+"<<cycles<<"  ");
      }
      else
      {
         DEBUG_COUT_IF (state, "DEPS ");
         for(uint32_t j = 0; j < std::min(e->uop->getDependenciesLength(), 4U); j++) {
            DEBUG_COUT_IF (state, std::dec << e->uop->getDependency(j) << " ");
         }
         if (e->uop->getDependenciesLength() > 4) {
            DEBUG_COUT_IF (state, "...");
         }
      }
      DEBUG_COUT_IF (std::cout, std::left<<std::setw(48)<<state.str()<<"   ");
      DEBUG_COUT_IF (std::cout, std::right<<std::setw(10)<<e->uop->getSequenceNumber()<<"  ");
      if (e->uop->getMicroOp()->isLoad())
         DEBUG_COUT_IF (std::cout, "LOAD      ");
      else if (e->uop->getMicroOp()->isStore())
         DEBUG_COUT_IF (std::cout, "STORE     ");
      else
         DEBUG_COUT_IF (std::cout, "EXEC ("<<std::right<<std::setw(2)<<e->uop->getExecLatency()<<") ");
      if (e->uop->isFirst()) {
         DEBUG_COUT_IF (std::cout, "F");
      } else if (e->uop->isLast()) {
         DEBUG_COUT_IF (std::cout, "L");
      } else {
         DEBUG_COUT_IF (std::cout, " ");
      }
      if (e->uop->isVirtuallyIssued()) {
         DEBUG_COUT_IF (std::cout, "V");
      } else {
         DEBUG_COUT_IF (std::cout, " ");
      }
      if (e->uop->getMicroOp()->getInstruction())
      {
         DEBUG_COUT_IF (std::cout, std::hex<<e->uop->getMicroOp()->getInstruction()->getAddress()<<std::dec<<": "
                        <<e->uop->getMicroOp()->getInstruction()->getDisassembly());
         if (e->uop->getMicroOp()->isLoad() || e->uop->getMicroOp()->isStore())
            DEBUG_COUT_IF (std::cout, "  {0x"<<std::hex<<e->uop->getAddress().address<<std::dec<<"}");
      }
      else
         DEBUG_COUT_IF (std::cout, "(dynamic)");

      if (e->uop->getMicroOp()->isVecMem()) {
         if (e->uop->isPreloadDone()) {
            DEBUG_COUT_IF (std::cout, " PRELD");
         } else {
            DEBUG_COUT_IF (std::cout, "      ");
         }
      }

      if (e->uop->getMicroOp()->isLoad() || e->uop->getMicroOp()->isStore()) {
         DEBUG_COUT_IF (std::cout, "(" << HitWhereString(e->uop->getDCacheHitWhere()) << ", "
                        << e->uop->getExecLatency() << ")");
      }
      DEBUG_COUT_IF (std::cout, std::endl);

      if (i < m_num_in_rob &&
         //  e->uop->isInLPIQ() &&
          !e->uop->isReserveInst() &&  // In-Orderの命令はVSTQに入れない
          e->uop->getMicroOp()->isVecStore()) {
         // fprintf (stderr, "inflight Vector Store %ld\n", e->uop->getSequenceNumber());
         vecstore_count += 1;
      }
   }

   // vector_inorder (ReOVE) はベクトルリネームを持たず RegisterManager 側で確保を
   // バイパスするため、ROB から再構成した確保数と突き合わせる不変条件は成立しない
   // (常に 32 のまま)。リネームが有効なときだけ検査する。
   if (enable_check && !vector_inorder &&
       (vecreg_normal_alloc_count + 32 + vecreg_lowpri_alloc_count != m_reg_manager->getAllocVectorRegister())) {
      printRob(true, false);
      LOG_ASSERT_ERROR (false, "Cycle = %ld\nVec register count failed.\n"
                        "  vecreg_normal_alloc_count(%ld) + 32 + getNonPriVectorRegisters(%ld) = %d\n"
                        "  getAllocVectorRegister = %d\n",
                        now.getCycleCount(),
                        vecreg_normal_alloc_count, vecreg_lowpri_alloc_count,
                        vecreg_normal_alloc_count + 32 + vecreg_lowpri_alloc_count,
                        m_reg_manager->getAllocVectorRegister());
   }

   // if (enable_check && !m_vec_store_inorder &&
   //    (vec_store_queue_max - vec_store_queue != vecstore_count)) {
   //    printRob(true, false);
   //    LOG_ASSERT_ERROR(false,
   //                  "Vec store count mismatch : vec_store_queue = %ld, vecstore_count = %ld\n",
   //                  vec_store_queue, vecstore_count);
   // }
}


void RobTimer::setVSETDependencies(DynamicMicroOp& microOp, uint64_t lowestValidSequenceNumber)
{
  dl::Decoder *dec = Sim()->getDecoder();

  if (dec->is_vsetvl(microOp.getMicroOp()->getInstructionOpcode())) {
    m_vsetvl_producer = microOp.getSequenceNumber();
  } else if (dec->is_vector(microOp.getMicroOp()->getInstructionOpcode(),
                            microOp.getMicroOp()->getDecodedInstruction())) {
    if (m_vsetvl_producer != INVALID_SEQNR && m_vsetvl_producer >= lowestValidSequenceNumber) {
      microOp.addDependency(m_vsetvl_producer);
    }
  }
}


void RobTimer::preloadInstruction(uint64_t rob_idx)
{
   RobEntry *entry = &rob[rob_idx];
   DynamicMicroOp &uop = *entry->uop;

   ROB_DEBUG_PRINTF ("PRELOAD TRY %ld, %s\n", uop.getSequenceNumber(), entry->uop->getMicroOp()->toShortString().c_str());

   if ((uop.getMicroOp()->isLoad() || uop.getMicroOp()->isStore())
       && uop.getDCacheHitWhere() == HitWhere::UNKNOWN) {
      // Vector instruction, previous access merge, it can be skipped

      if (!uop.getMemAccessMerge()) {
         uint64_t access_size_scale = uop.getMicroOp()->isVector() ? uop.getNumMergedInst() + 1 : 1;
         /* MemoryResult res = */ m_core->accessMemory(
             Core::NONE,
             Core::PRELOAD,
             uop.getAddress().address,
             NULL,
             uop.getMicroOp()->getMemoryAccessSize() * access_size_scale,
             Core::MEM_MODELED_RETURN,
             static_cast<uint64_t>(NULL),
             uop.getSequenceNumber(),
             now.getElapsedTime(),
             false /* use_prefetch*/
         );

         // if (enable_rob_timer_log && now.getCycleCount() >= rob_start_cycle) {
         fprintf (stderr, "PRELOAD seqid=%ld, addr=%08lx, %s\n",
                  uop.getSequenceNumber(),
                  uop.getAddress().address,
                  uop.getMicroOp()->getInstruction()->getDisassembly().c_str());
         // }
         ROB_DEBUG_PRINTF ("  Early preload : tryIssue succeeded %s, rod_idx = %ld, index = %ld\n",
                           uop.getMicroOp()->toShortString().c_str(),
                           rob_idx,
                           uop.getSequenceNumber());
         uop.setPreloadDone();
         KANATA_PRINTF ("S\t%ld\t%d\t%s\n", entry->global_sequence_id, 0, "P");
         KANATA_PRINTF ("L\t%ld\t%d\tAddress=%08lx\n", entry->global_sequence_id, 1, uop.getAddress().address);
         m_kanata_generated_in_this_region = true;

         m_preload_count ++;
         UpdatePreloadStats (&uop);
      } else {
         ROB_DEBUG_PRINTF ("  TRY %ld Failure. Merge access failed\n", uop.getSequenceNumber());
      }
   } else {
      ROB_DEBUG_PRINTF ("  TRY %ld Failure. DCacheHitWhere failed\n", uop.getSequenceNumber());
   }
}

bool RobTimer::InsertLPIQ (DynamicMicroOp *uop, DynamicMicroOp::lpiq_t reason)
{
   if (m_lpiq_fifo.size() < LPIQ_SIZE) {
      if (m_lpiq_fifo.size() > 0) {
         LOG_ASSERT_ERROR(m_lpiq_fifo.back() <= uop->getSequenceNumber(), "1. inserted FIFO age should be larger than last entry");
      }

      LOG_ASSERT_ERROR (m_lpiq_fifo.back() != uop->getSequenceNumber(), "uop is same as dispatch.back() = %ld\n", uop->getSequenceNumber());

      m_lpiq_fifo.push_back(uop->getSequenceNumber());
      m_lpiq_inserted ++;
      uop->setCommitDependency (reason);
      uop->setLPIQ ();
      m_last_lpiq_sequencenumber = uop->getSequenceNumber();
      UpdateLPIQStats(uop);

      RobEntry *uop_entry = this->findEntryBySequenceNumber(uop->getSequenceNumber());
      uop_entry->lpiq_inserted = now.getCycleCount();

      ROB_DEBUG_PRINTF ("InsertLPIQ : uop_idx=%ld %s reason=%d\n", uop->getSequenceNumber(),
                        uop->getMicroOp()->getInstruction()->getDisassembly().c_str(), reason);

      return true;
   } else {
      LOG_ASSERT_ERROR(false, "LPIQ fullfilled. Currently it's not supported. Consired increasing LPIQ_SIZE");
      // m_lpiq_overflow++;
      // return false;
   }
}


// ----------------------------------------------------
// If Vector Memory Store,
// ----------------------------------------------------
bool RobTimer::ReserveVSTQ (uint64_t rob_idx)
{
   RobEntry *entry = &rob.at(rob_idx);
   DynamicMicroOp *uop = entry->uop;

   // if (!uop->isFirst()) {
   //    return true;
   // }

   if (uop->getMicroOp()->isVecStore()) {
      // fprintf (stderr, "ReserveVSTQ seqId=%ld, ", uop->getSequenceNumber());
      if (vec_store_queue == 0) {
         // ここに到達したということは、ベクトル命令のベクトル資源が枯渇したことを意味するので、FIFOに格納する。
         if (m_vec_reserve_policy == vec_reserve_policy_t::VecReserveWhenFull && m_lpiq_fifo.size() < LPIQ_SIZE) {
            // if (m_lpiq_fifo.size() > 0) {
            //    LOG_ASSERT_ERROR(m_lpiq_fifo.back() < uop->getSequenceNumber(),
            //                     "0. inserted FIFO age should be larger than last entry");
            // }
            if (m_lpiq_fifo.back() == uop->getSequenceNumber()) {
               // RegisterチェックでW-FIFOに依存関係のあるベクトルストアで，
               // かつSTQの数が足りない
               // --> ハザードの種類をSQに置き換える
               uop->setCommitDependency (DynamicMicroOp::lpiq_t::SQ);
            } else {
               m_lpiq_fifo.push_back(uop->getSequenceNumber());
               m_lpiq_inserted ++;
               UpdateLPIQStats(uop);
               uop->setCommitDependency (DynamicMicroOp::lpiq_t::SQ);
               uop->setLPIQ();
            }
            // fprintf (stderr, "setCommitDependency()\n");
            return true;
         } else {
            // fprintf (stderr, "LPIQ full\n");
            return false;
         }
      } else {
         // fprintf (stderr, "Allocate VSTQ\n");
         vec_store_queue -= 1;
         return true;
      }
   } else {
      // fprintf (stderr, "non Vector Store\n");
      return true;
   }
}


void RobTimer::releaseLPIQ ()
{
   if (m_lpiq_fifo.size() > 0) {
      RobEntry *lpiq_front_entry = this->findEntryBySequenceNumber(m_lpiq_fifo.front());
      if (lpiq_front_entry->uop->isInLPIQ() &&
          lpiq_front_entry->lpiq_inserted > now.getCycleCount() &&
          lpiq_front_entry->uop->getCommitDependency() == DynamicMicroOp::lpiq_t::RESOLVED) {
         lpiq_front_entry->uop->removeCommitDependency();
         m_lpiq_fifo.pop_front();
         lpiq_front_entry->uop->unsetLPIQ ();
         KANATA_PRINTF ("E\t%ld\t%d\t%s\n", lpiq_front_entry->global_sequence_id, 0, "Wf");
         KANATA_PRINTF ("S\t%ld\t%d\t%s\n", lpiq_front_entry->global_sequence_id, 0, "Ds");
         lpiq_front_entry->lpiq_released = now.getCycleCount();
         UpdateVectorLPIQStats (lpiq_front_entry->uop,
                                lpiq_front_entry->lpiq_released - lpiq_front_entry->lpiq_inserted);
         // if (lpiq_front_entry->uop->getMicroOp()->getInstruction()->getAddress() == 0x149a8) {
         //    fprintf (stderr, "0x149a8 LPIQ latency = %ld\n",
         //             lpiq_front_entry->lpiq_released - lpiq_front_entry->lpiq_inserted);
         // }
         ROB_DEBUG_PRINTF ("RobTimer::releaseLPIQ succeeded : uop_idx=%ld %s\n",
                           lpiq_front_entry->uop->getSequenceNumber(),
                           lpiq_front_entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
      } else {
         ROB_DEBUG_PRINTF ("RobTimer::releaseLPIQ failed : uop_idx=%ld %s\n",
                           lpiq_front_entry->uop->getSequenceNumber(),
                           lpiq_front_entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
      }
   } else {
      ROB_DEBUG_PRINTF ("RobTimer::releaseLPIQ none\n");
   }

   return;
}

// (2026-11-14) 1本化: 要素単位でない(要素間・幅変換・マスク宛先)命令は対象外
static bool vreuseEligibleOp(const std::string &op)
{
   static const char *ex[] = {"vrgather", "vslide", "vfslide", "vred", "vfred", "vwred", "vfwred",
                              "vw", "vfw", "vn", "vfn", "vcompress", "viota", "vms", "vmf",
                              "vmadc", "vmsbc", "vzext", "vsext", "vid", nullptr};
   for (int i = 0; ex[i]; i++)
      if (op.compare(0, strlen(ex[i]), ex[i]) == 0) return false;
   return true;
}

static int vreuseRegIdx(const char *s)
{
   if (s[0] != 'v' || s[1] < '0' || s[1] > '9') return -1;
   int k = atoi(s + 1);
   return (k >= 0 && k < 32) ? k : -1;
}

void RobTimer::vreuseDispatch(RobEntry *entry)
{
   DynamicMicroOp *u = entry->uop;
   const MicroOp *mo = u->getMicroOp();
   if (!mo->isVector()) return;
   dl::Decoder *dec = Sim()->getDecoder();
   if (u->isFirst()) {
      m_vdisp_grp = u->getSequenceNumber();
      VGrp &g = m_vgrp[m_vdisp_grp];
      g = VGrp();
      std::string dis = mo->getInstruction()->getDisassembly().c_str();
      g.elig = vreuseEligibleOp(dis.substr(0, dis.find_first_of(" \t")));
   }
   auto git = m_vgrp.find(m_vdisp_grp);
   if (git == m_vgrp.end()) return;
   VGrp &g = git->second;
   for (uint32_t k = 0; k < mo->getSourceRegistersLength(); k++) {
      if (!dec->is_reg_vector(mo->getSourceRegister(k))) continue;
      int r = vreuseRegIdx(mo->getSourceRegisterName(k).c_str());
      if (r < 0) continue;
      UInt64 v = m_vcur[r];
      if (std::find(g.src.begin(), g.src.end(), v) == g.src.end()) {
         g.src.push_back(v);
         m_vval[v].readers++;
      }
   }
   for (uint32_t k = 0; k < mo->getDestinationRegistersLength(); k++) {
      if (!dec->is_reg_vector(mo->getDestinationRegister(k))) continue;
      int r = vreuseRegIdx(mo->getDestinationRegisterName(k).c_str());
      if (r >= 0 && std::find(g.dst.begin(), g.dst.end(), r) == g.dst.end()) g.dst.push_back(r);
   }
   if (u->isLast()) {
      for (int r : g.dst) {
         UInt64 old = m_vcur[r];
         auto it = m_vval.find(old);
         if (it != m_vval.end()) { it->second.killed = true; it->second.killer = m_vdisp_grp; }
         g.killed.push_back(old);
         m_vcur[r] = m_vdisp_grp;
         m_vval[m_vdisp_grp] = VVal{0, false, false, 0};
      }
   }
}

bool RobTimer::vreuseTry(RobEntry *first)
{
   UInt64 seq = first->uop->getSequenceNumber();
   auto git = m_vgrp.find(seq);
   if (git == m_vgrp.end() || !git->second.elig || git->second.dst.size() != 1) return false;
   for (UInt64 v : git->second.src) {
      auto it = m_vval.find(v);
      if (it == m_vval.end()) continue;
      VVal &x = it->second;
      if (x.readers == 1 && x.killed && !x.reused) {
         x.reused = true;
         m_reuse_grp.insert(seq);
         m_vreg_reuse++;
         if (x.killer == seq) m_vreg_reuse_inplace++;
         return true;
      }
   }
   return false;
}

bool RobTimer::vreuseCommit(RobEntry *entry)
{
   DynamicMicroOp *u = entry->uop;
   if (!u->getMicroOp()->isVector()) return false;
   if (u->isFirst()) m_vcommit_grp = u->getSequenceNumber();
   if (!u->isLast()) return false;
   bool reused = m_reuse_grp.erase(m_vcommit_grp) > 0;
   auto git = m_vgrp.find(m_vcommit_grp);
   if (git != m_vgrp.end()) {
      for (UInt64 v : git->second.killed) m_vval.erase(v);   // 旧値の読み手は全て commit 済み
      m_vgrp.erase(git);
   }
   const MicroOp *mo = u->getMicroOp();
   return reused && mo->getDestinationRegistersLength() != 0 &&
          Sim()->getDecoder()->is_reg_vector(mo->getDestinationRegister(0));
}

// (2026-11-14) vreg lifetime limit study tracer
void RobTimer::vlifeTrace(RobEntry *entry)
{
   auto period = m_core->getDvfsDomain()->getPeriod();
   auto cyc = [&](SubsecondTime t) -> UInt64 {
      return (t == SubsecondTime::MaxTime()) ? (UInt64)-1 : (UInt64)SubsecondTime::divideRounded(t, period);
   };
   const MicroOp *mo = entry->uop->getMicroOp();
   dl::Decoder *dec = Sim()->getDecoder();
   UInt64 d = cyc(entry->dispatched), i = cyc(entry->issued), dn = cyc(entry->done);
   if (entry->uop->isFirst() || m_vlife_nuop == 0) {
      m_vlife_seq0 = entry->uop->getSequenceNumber();
      m_vlife_d0 = d; m_vlife_i0 = i; m_vlife_i1 = i; m_vlife_c0 = dn; m_vlife_c1 = dn; m_vlife_nuop = 0;
      m_vlife_rsv = entry->uop->isReserveInst() ? 1 : 0;
      m_vlife_nrm = entry->uop->getVecNormalAtAlloc() ? 1 : 0;
      m_vlife_src.clear(); m_vlife_dst.clear();
   } else {
      m_vlife_d0 = std::min(m_vlife_d0, d);
      m_vlife_i0 = std::min(m_vlife_i0, i); m_vlife_i1 = std::max(m_vlife_i1, i);
      m_vlife_c0 = std::min(m_vlife_c0, dn); m_vlife_c1 = std::max(m_vlife_c1, dn);
   }
   m_vlife_nuop++;
   for (uint32_t k = 0; k < mo->getSourceRegistersLength(); k++) {
      if (!dec->is_reg_vector(mo->getSourceRegister(k))) continue;
      std::string n = mo->getSourceRegisterName(k).c_str();
      if (std::find(m_vlife_src.begin(), m_vlife_src.end(), n) == m_vlife_src.end()) m_vlife_src.push_back(n);
   }
   for (uint32_t k = 0; k < mo->getDestinationRegistersLength(); k++) {
      if (!dec->is_reg_vector(mo->getDestinationRegister(k))) continue;
      std::string n = mo->getDestinationRegisterName(k).c_str();
      if (std::find(m_vlife_dst.begin(), m_vlife_dst.end(), n) == m_vlife_dst.end()) m_vlife_dst.push_back(n);
   }
   if (!entry->uop->isLast()) return;
   if (!m_vlife_src.empty() || !m_vlife_dst.empty()) {
      std::string s, t;
      for (auto &x : m_vlife_dst) { if (!t.empty()) t += ","; t += x; }
      for (auto &x : m_vlife_src) { if (!s.empty()) s += ","; s += x; }
      std::string dis = mo->getInstruction()->getDisassembly().c_str();
      std::string op = dis.substr(0, dis.find_first_of(" \t"));
      fprintf(m_vlife_fp, "%lu %lx %lu %lu %lu %lu %lu %lu %d %d %lu %s %s %s\n",
              (unsigned long)m_vlife_seq0, (unsigned long)mo->getInstruction()->getAddress(),
              (unsigned long)m_vlife_d0, (unsigned long)m_vlife_i0, (unsigned long)m_vlife_i1,
              (unsigned long)m_vlife_c0, (unsigned long)m_vlife_c1, (unsigned long)now.getCycleCount(),
              m_vlife_rsv, m_vlife_nrm, (unsigned long)m_vlife_nuop,
              t.empty() ? "-" : t.c_str(), s.empty() ? "-" : s.c_str(), op.c_str());
   }
   m_vlife_nuop = 0;
}

// (2026-11-14) delayed allocation: issue 時にベクトル物理レジスタを確保する。
//   グループ(多 uop 命令)の確保は first uop の entry に記録し、どの uop が先に issue しても 1 回だけ確保する。
//   デッドロック回避: 通常は (使用数 + reserve < max) のときだけ確保でき、ROB 内最古の未割当グループだけが
//   最後の reserve 本を使える。それより古い vec 書き込みは全て確保済みなので、最古は必ず進み commit で解放が回る。
bool RobTimer::vregTryAllocAtIssue(uint64_t idx)
{
   RobEntry *entry = &rob.at(idx);
   const MicroOp *mo = entry->uop->getMicroOp();
   if (mo->getDestinationRegistersLength() == 0 || !Sim()->getDecoder()->is_reg_vector(mo->getDestinationRegister(0)))
      return true;
   uint64_t j = idx;
   while (j > 0 && !rob.at(j).uop->isFirst()) j--;
   RobEntry *first = &rob.at(j);
   if (!first->uop->isFirst())   // first は既に commit 済み = 確保済み
      return true;
   if (first->vreg_alloc_done)
      return true;
   if (m_vec_reuse && vreuseTry(first)) {
      first->vreg_alloc_done = true;
      if (first->uop->getSequenceNumber() == m_oldest_unalloc_seq) m_oldest_unalloc_seq = UINT64_MAX;
      return true;
   }
   UInt64 cnt = m_reg_manager->getAllocVectorRegister();
   UInt64 mx  = m_reg_manager->getMaxVectorRegister();
   bool oldest = (first->uop->getSequenceNumber() == m_oldest_unalloc_seq);
   bool ok = (cnt + m_vec_alloc_reserve < mx) || (oldest && cnt < mx);
   if (!ok) {
      m_vreg_issue_block++;
      return false;
   }
   if (!(cnt + m_vec_alloc_reserve < mx)) m_vreg_issue_reserve_used++;
   RegisterManager::AllocResult_t r = m_reg_manager->AllocateNormalVecRegister(first->uop);
   LOG_ASSERT_ERROR(r == RegisterManager::AllocSuccess, "vregTryAllocAtIssue: allocation failed unexpectedly");
   first->vreg_alloc_done = true;
   if (oldest) m_oldest_unalloc_seq = UINT64_MAX;
   return true;
}
