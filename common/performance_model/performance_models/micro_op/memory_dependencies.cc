#include <cstdio>
#include <cstdlib>
#include <stdint.h>
#include <stdint.h>
#include <functional>
#include <random>
#include <algorithm>
#include <vector>
#include "memory_dependencies.h"
#include "dynamic_micro_op.h"
#include "stats.h"
#include "itostr.h"
#include "simulator.h"
#include "hooks_manager.h"

// ---- メモリアクセス・トレース (ヒートマップ / load-store 衝突可視化用) ----
// 環境変数 MEMTRACE_CSV にパスを指定した時のみ出力。通常 run には無影響。
// 1 行 = 1 メモリ uop: type(L/S),seqnr,pc,pa,size,vec,conflict,store_pa
static FILE *memtrace_get() {
   static FILE *fp = nullptr;
   static bool inited = false;
   if (!inited) {
      inited = true;
      const char *p = getenv("MEMTRACE_CSV");
      if (p && *p) {
         fp = std::fopen(p, "w");
         if (fp) std::fprintf(fp, "type,seqnr,pc,pa,size,vec,conflict,store_pa\n");
      }
   }
   return fp;
}

MemoryDependencies::MemoryDependencies()
    : m_gather_scatter_merge(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/gather_scatter_merge", 0)),
      m_cfg_vldq_merge (Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/vldq_merge", 0)),
      m_vldq_merge_slots (Sim()->getCfg()->getInt("perf_model/core/rob_timer/vldq_merge_slots")),
      m_cfg_bloom_filter(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/bloom_filter", 0)),
      m_cfg_bloom_filter_len (Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_length")),
      m_cfg_bloom_filter_addr_lsb (Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_addr_lsb")),
      m_cfg_bloom_filter_num_hashes (Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_num_hashes")),
      m_cfg_bloom_filter_hash (Sim()->getCfg()->getString("perf_model/core/rob_timer/bloom_filter_hash")),
      m_cfg_bloom_filter_span (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/bloom_filter_span", false)),
      m_cfg_bloom_filter_unit_lsb (Sim()->getCfg()->hasKey("perf_model/core/rob_timer/bloom_filter_unit_lsb")
                                   ? Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_unit_lsb") : 0),
      m_cfg_bloom_filter_other_lsb (Sim()->getCfg()->hasKey("perf_model/core/rob_timer/bloom_filter_other_lsb")
                                    ? Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_other_lsb") : 0),
      m_cfg_memdep_exact_span (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/memdep_exact_span", false)),
      m_cfg_bloom_filter_all_matches (Sim()->getCfg()->getBoolDefault("perf_model/core/rob_timer/bloom_filter_all_matches", false)),
      m_l1d_block_size(Sim()->getCfg()->getInt("perf_model/l1_dcache/cache_block_size")),
      m_vlen(Sim()->getCfg()->getInt("general/vlen")),
      producers(Sim()->getCfg()->getInt("perf_model/core/interval_timer/window_size")) // Maximum size should be one ROB worth of instructions
{
   clear();
   m_cur_bloom_lsb = (unsigned) m_cfg_bloom_filter_addr_lsb;

   registerStatsMetric("memory_access", 0, "num_vldq_conflict_check", &m_num_vldq_conflict_check);
   registerStatsMetric("memory_access", 0, "num_vldq_conflict",       &m_num_vldq_conflict);
   registerStatsMetric("memory_access", 0, "num_vldq_conflict_false_positive", &m_num_vldq_conflict_false_positive);
   // (2026-10-30 #95) 影の正確照合
   registerStatsMetric("memory_access", 0, "num_vldq_true_dep",          &m_num_vldq_true_dep);
   registerStatsMetric("memory_access", 0, "num_vldq_missed_true_dep",   &m_num_vldq_missed_true_dep);
   registerStatsMetric("memory_access", 0, "num_vldq_missed_older",      &m_num_vldq_missed_older);
   registerStatsMetric("memory_access", 0, "num_vldq_fp_span",           &m_num_vldq_fp_span);
   registerStatsMetric("memory_access", 0, "num_memdep_true_dep",        &m_num_memdep_true_dep);
   registerStatsMetric("memory_access", 0, "num_memdep_missed_true_dep", &m_num_memdep_missed_true_dep);
   registerStatsMetric("memory_access", 0, "num_vldq_dep_capped",        &m_num_vldq_dep_capped);
   for (int k = 0; k < 2; ++k) {
      const String s = k == 0 ? "lu" : "lo";
      registerStatsMetric("memory_access", 0, "num_vldq_check_" + s,       &m_num_vldq_check_kind[k]);
      registerStatsMetric("memory_access", 0, "num_vldq_fpc_intra_" + s,   &m_num_vldq_fpc_intra[k]);
      registerStatsMetric("memory_access", 0, "num_vldq_fpc_spatial_" + s, &m_num_vldq_fpc_spatial[k]);
      registerStatsMetric("memory_access", 0, "num_vldq_fpc_hash_" + s,    &m_num_vldq_fpc_hash[k]);
   }
   registerStatsMetric("memory_access", 0, "num_vldq_fpc_st_scalar", &m_num_vldq_fpc_store[0]);
   registerStatsMetric("memory_access", 0, "num_vldq_fpc_st_vunit",  &m_num_vldq_fpc_store[1]);
   registerStatsMetric("memory_access", 0, "num_vldq_fpc_st_vother", &m_num_vldq_fpc_store[2]);

   LOG_ASSERT_ERROR(!(m_cfg_bloom_filter && (m_cfg_bloom_filter_span || m_cfg_bloom_filter_unit_lsb || m_cfg_bloom_filter_other_lsb)
                      && m_cfg_bloom_filter_hash != "rotchunk_xorfold"),
                    "bloom_filter_span / bloom_filter_unit_lsb は bloom_filter_hash=rotchunk_xorfold でのみ実装");

   // (2026-08-03) gather幅別 FP ヒストグラム: bloom_check_w{W} / bloom_fp_w{W} (W=0..BLOOM_WIDTH_MAX)
   for (unsigned w = 0; w <= BLOOM_WIDTH_MAX; ++w) {
      registerStatsMetric("memory_access", 0, "bloom_check_w" + itostr(w), &m_bloom_check_by_width[w]);
      registerStatsMetric("memory_access", 0, "bloom_fp_w" + itostr(w), &m_bloom_fp_by_width[w]);
   }

   // (2026-08-04) PC別 FP 集中度を ROI 区間で計測(begin=リセット / end=CSVダンプ)
   Sim()->getHooksManager()->registerHook(HookType::HOOK_ROI_BEGIN, MemoryDependencies::hookRoiBeginFp, (UInt64)this);
   Sim()->getHooksManager()->registerHook(HookType::HOOK_ROI_END, MemoryDependencies::hookRoiEndFp, (UInt64)this);
}

// (2026-08-03) 直前命令(幅 m_cur_bloom_width)の check/fp を幅バケットへ確定しリセット。
void MemoryDependencies::flushBloomWidthHistogram()
{
   if (m_cur_bloom_width > 0) {
      unsigned wi = (m_cur_bloom_width > BLOOM_WIDTH_MAX) ? BLOOM_WIDTH_MAX : m_cur_bloom_width;
      m_bloom_check_by_width[wi] += m_cur_bloom_checks;
      m_bloom_fp_by_width[wi]    += m_cur_bloom_fp;
   }
   m_cur_bloom_width  = 0;
   m_cur_bloom_checks = 0;
   m_cur_bloom_fp     = 0;
}

MemoryDependencies::~MemoryDependencies()
{
   dumpFpByPc();   // (2026-08-04) PC別 FP 集中度を CSV に吐く
}

void MemoryDependencies::mergeVLDQAddressMultiSlot(DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   uint64_t pa = physicalAddress;
   uint64_t size = memorySize;
   uint64_t aligned_base, aligned_size;

   // スロットの初期化（必要なら）
   if (vldq_base_addresses.size() != m_vldq_merge_slots) {
      vldq_base_addresses.resize(m_vldq_merge_slots);
      vldq_base_sizes.resize(m_vldq_merge_slots);
      vldq_base_masks.resize(m_vldq_merge_slots);
      vldq_slots_used.assign(m_vldq_merge_slots, false);
   }

   // Step 1: 既存スロットの重複チェック
   for (unsigned int i = 0; i < m_vldq_merge_slots; ++i) {
      if (!vldq_slots_used[i]) continue;

      uint64_t base = vldq_base_addresses[i];
      uint64_t end = base + vldq_base_sizes[i];
      uint64_t pa_end = pa + size;

      bool overlap = !(pa_end <= base || pa >= end); // 範囲がかぶっているか

         if (overlap) {
         // 既存スロットに統合
         calculate_aligned_base_and_power2_size(pa, size, vldq_base_addresses[i],
                                                vldq_base_sizes[i],
                                                &aligned_base, &aligned_size);
         vldq_base_addresses[i] = aligned_base;
         vldq_base_sizes[i] = aligned_size;
         vldq_base_masks[i] &= ~(pa ^ aligned_base);

         physicalAddress = aligned_base;
         memorySize = aligned_size;

         fprintf (stderr, "VLDQ found merge slot(%d): PC=0x%08lx %s: 0x%08lx, %lx merged into 0x%08lx, %lx\n", 
                  i, microOp.getMicroOp()->getInstruction()->getAddress(),
                  microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
                  pa, size, physicalAddress, memorySize);
         return;
      }
   }

   // 空きスロットを探す
   for (unsigned int i = 0; i < m_vldq_merge_slots; ++i) {
      if (!vldq_slots_used[i]) {
         aligned_size = m_vlen / 8;
         // aligned_size = size;
         aligned_base = pa & ~(aligned_size - 1);
         vldq_base_addresses[i] = aligned_base;
         vldq_base_sizes[i] = aligned_size;
         vldq_base_masks[i] = ~(aligned_size - 1);
         vldq_slots_used[i] = true;

         physicalAddress = aligned_base;
         memorySize = aligned_size;

         fprintf (stderr, "VLDQ initial slot(%d): PC=0x%08lx %s: 0x%08lx, %lx\n", 
                  i, microOp.getMicroOp()->getInstruction()->getAddress(),
                  microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
                  physicalAddress, memorySize);
         return;
      }
   }

   // すべてのスロットが使用中 → 近いスロットを見つけてマージ
   uint64_t min_distance = UINT64_MAX;
   unsigned int chosen = 0;
   for (unsigned int i = 0; i < m_vldq_merge_slots; ++i) {
      uint64_t dist = (pa > vldq_base_addresses[i])
                           ? pa - vldq_base_addresses[i]
                           : vldq_base_addresses[i] - pa;
      if (dist < min_distance) {
         min_distance = dist;
         chosen = i;
      }
   }

   // 選ばれたスロットとマージ
   calculate_aligned_base_and_power2_size(pa, size, vldq_base_addresses[chosen],
                                          vldq_base_sizes[chosen],
                                          &aligned_base, &aligned_size);

   vldq_base_addresses[chosen] = aligned_base;
   vldq_base_sizes[chosen] = aligned_size;
   vldq_base_masks[chosen] &= ~(pa ^ aligned_base);

   fprintf(stderr, "VLDQ overflow merge slot(%d): PC=0x%08lx %s: 0x%08lx, %lx merged into 0x%08lx, %lx\n", 
           chosen, microOp.getMicroOp()->getInstruction()->getAddress(),
           microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
           pa, size, aligned_base, aligned_size);

   physicalAddress = aligned_base;
   memorySize = aligned_size;
}


// STLベースのハッシュ関数実装
namespace stl_hash {

// 1. STLのstd::hashを使用（シンプル）
uint64_t stl_hash(uint64_t key) {
   std::hash<uint64_t> hasher;
   return hasher(key);
}

// 2. 線形合同法ベースのハッシュ（STLのstd::linear_congruential_engine風）
uint64_t lcg_hash(uint64_t key) {
   // 線形合同法のパラメータ（ANSI C標準）
   const uint64_t a = 1103515245ULL;
   const uint64_t c = 12345ULL;
   const uint64_t m = (1ULL << 31);
   
   return (a * key + c) % m;
}

// 3. シード付きハッシュ（STLのstd::seed_seq風）
uint64_t seeded_hash(uint64_t key) {
   // シードとしてkeyを使用
   std::mt19937_64 rng(key);
   return rng();
}

} // namespace stl_hash

uint64_t xor_fold_hash(uint64_t address, unsigned int N) {
   assert(N > 0 && N <= 64);

   uint64_t mask = (N == 64) ? ~0ULL : ((1ULL << N) - 1);
   uint64_t result = 0;

   // 繰り返しNビットずつ取り出してXOR
   for (int shift = 0; shift < 64; shift += N) {
      result ^= (address >> shift) & mask;
   }

   return result & mask;
}

static void append_bloom_false_positive_log(const char *tag,
                                            const DynamicMicroOp &microOp,
                                            uint64_t load_address,
                                            uint64_t load_size,
                                            uint64_t store_address,
                                            uint64_t store_size,
                                            uint64_t load_in0,
                                            uint64_t load_in1,
                                            uint64_t load_in2,
                                            uint64_t store_in0,
                                            uint64_t store_in1,
                                            uint64_t store_in2,
                                            uint64_t hash0,
                                            uint64_t hash1,
                                            uint64_t hash2)
{
   FILE *fp = std::fopen("vldq_bloom_false_positive.log", "a");
   if (!fp) return;
   std::fprintf(fp,
                "%s PC=%08lx %s: LD=0x%08lx,%lu ST=0x%08lx,%lu "
                "IN_LD={0x%08lx,0x%08lx,0x%08lx} IN_ST={0x%08lx,0x%08lx,0x%08lx} "
                "HASH={%lu,%lu,%lu}\n",
                tag,
                microOp.getMicroOp()->getInstruction()->getAddress(),
                microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(),
                load_address, load_size,
                store_address, store_size,
                load_in0, load_in1, load_in2,
                store_in0, store_in1, store_in2,
                hash0, hash1, hash2);
   std::fclose(fp);
}


void MemoryDependencies::RegisterBloomFilter (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   uint64_t pa_biased = physicalAddress >> m_cfg_bloom_filter_addr_lsb;
   uint64_t load_hash0 = xor_fold_hash(stl_hash::stl_hash(pa_biased),      m_cfg_bloom_filter_len);
   uint64_t load_hash1 = xor_fold_hash(stl_hash::lcg_hash(pa_biased),      m_cfg_bloom_filter_len);
   uint64_t load_hash2 = xor_fold_hash(stl_hash::seeded_hash(pa_biased),   m_cfg_bloom_filter_len);

   if (microOp.getMicroOp()->isFirst()) {
      // Clear the bloom filter list if this is the first load
      bloom_filter_list.clear();
   }

   bloom_filter_list.insert (load_hash0);
   bloom_filter_list.insert (load_hash1);
   bloom_filter_list.insert (load_hash2);

   // if (microOp.getMicroOp()->isLast()) {
   //    fprintf (stderr, "  Bloom Filter: ");
   //    for (auto it = bloom_filter_list.begin(); it != bloom_filter_list.end(); ++it) {
   //       fprintf (stderr, "%ld, ", *it);
   //    }
   //    fprintf (stderr, "\n");
   // }

   m_num_vldq_conflict_check ++;

   // There may be multiple entries with the same address, we want the latest one so traverse list in reverse order
   for(int i = producers.size() - 1; i >= 0; --i) {
      uint64_t st_pa_biased = producers.at(i).address >> m_cfg_bloom_filter_addr_lsb;
      uint64_t store_hash0 = xor_fold_hash(stl_hash::stl_hash(st_pa_biased),    m_cfg_bloom_filter_len);
      uint64_t store_hash1 = xor_fold_hash(stl_hash::lcg_hash(st_pa_biased),    m_cfg_bloom_filter_len);
      uint64_t store_hash2 = xor_fold_hash(stl_hash::seeded_hash(st_pa_biased), m_cfg_bloom_filter_len);
      if ((bloom_filter_list.find(store_hash0) != bloom_filter_list.end()) && 
          (bloom_filter_list.find(store_hash1) != bloom_filter_list.end()) && 
          (bloom_filter_list.find(store_hash2) != bloom_filter_list.end())) {
         // Found a match
         // fprintf (stderr, "  Bloom Filter found: PC=%08lx %s: 0x%08lx, %lx -> 0x%08lx, %lx. ST Hash %ld, %ld, %ld\n", microOp.getMicroOp()->getInstruction()->getAddress(),
         //          microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
         //          physicalAddress, memorySize, producers.at(i).address, producers.at(i).size,
         //          store_hash0, store_hash1, store_hash2);
         microOp.addDependency(producers.at(i).seqnr);
         // [DISAMBIG-HAZARD] mark as memory dep
         microOp.addMemoryDependency(producers.at(i).seqnr);

         m_num_vldq_conflict ++;
         uint64_t found_st_idx;
         uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);
         if (producerSequenceNumber == INVALID_SEQNR) /* producer not found */
         {
            // fprintf (stderr, " False positive found: PC=%08lx %s: 0x%08lx, %lx\n", microOp.getMicroOp()->getInstruction()->getAddress(),
            //          microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(),
            //          physicalAddress, memorySize);
            m_num_vldq_conflict_false_positive ++;
            append_bloom_false_positive_log("BF1", microOp, physicalAddress, memorySize,
                                            producers.at(i).address, producers.at(i).size,
                                            pa_biased, pa_biased, pa_biased,
                                            st_pa_biased, st_pa_biased, st_pa_biased,
                                            store_hash0, store_hash1, store_hash2);
         }
         return;
      }
   }
}

void MemoryDependencies::RegisterBloomFilter2 (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   const uint64_t pa_biased = physicalAddress >> m_cfg_bloom_filter_addr_lsb;
   const uint64_t total_len = m_cfg_bloom_filter_len;
   const uint64_t region0_len = std::max<uint64_t>(1, total_len / 2);   // wide region (low bits)
   const uint64_t region1_len = std::max<uint64_t>(1, total_len / 3);   // mid region
   const uint64_t region2_len = std::max<uint64_t>(1, total_len - region0_len - region1_len); // narrow region (high bits)
   const uint64_t region0_off = 0;
   const uint64_t region1_off = region0_len;
   const uint64_t region2_off = region0_len + region1_len;

   const uint64_t low_bits  = pa_biased & ((1ULL << 10) - 1);
   const uint64_t mid_bits  = pa_biased & ((1ULL << 20) - 1);
   const uint64_t high_bits = pa_biased;

   const uint64_t seed0 = 0x9e3779b97f4a7c15ULL;
   const uint64_t seed1 = 0xbf58476d1ce4e5b9ULL;
   const uint64_t seed2 = 0x94d049bb133111ebULL;

   const uint64_t load_hash0 =
      region0_off + xor_fold_hash(stl_hash::seeded_hash(low_bits  ^ seed0), region0_len);
   const uint64_t load_hash1 =
      region1_off + xor_fold_hash(stl_hash::seeded_hash(mid_bits  ^ seed1), region1_len);
   const uint64_t load_hash2 =
      region2_off + xor_fold_hash(stl_hash::seeded_hash(high_bits ^ seed2), region2_len);

   if (microOp.getMicroOp()->isFirst()) {
      // Clear the bloom filter list if this is the first load
      bloom_filter_list.clear();
   }

   bloom_filter_list.insert (load_hash0);
   bloom_filter_list.insert (load_hash1);
   bloom_filter_list.insert (load_hash2);

   m_num_vldq_conflict_check ++;

   // There may be multiple entries with the same address, we want the latest one so traverse list in reverse order
   for(int i = producers.size() - 1; i >= 0; --i) {
      uint64_t st_pa_biased = producers.at(i).address >> m_cfg_bloom_filter_addr_lsb;
      const uint64_t st_low_bits = st_pa_biased & ((1ULL << 10) - 1);
      const uint64_t st_mid_bits = st_pa_biased & ((1ULL << 20) - 1);
      const uint64_t st_high_bits = st_pa_biased;
      uint64_t store_hash0 =
         region0_off + xor_fold_hash(stl_hash::seeded_hash(st_low_bits  ^ seed0), region0_len);
      uint64_t store_hash1 =
         region1_off + xor_fold_hash(stl_hash::seeded_hash(st_mid_bits  ^ seed1), region1_len);
      uint64_t store_hash2 =
         region2_off + xor_fold_hash(stl_hash::seeded_hash(st_high_bits ^ seed2), region2_len);
      if ((bloom_filter_list.find(store_hash0) != bloom_filter_list.end()) && 
          (bloom_filter_list.find(store_hash1) != bloom_filter_list.end()) && 
          (bloom_filter_list.find(store_hash2) != bloom_filter_list.end())) {
         // Found a match
         // fprintf (stderr, "  Bloom Filter found: PC=%08lx %s: 0x%08lx, %lx -> 0x%08lx, %lx. ST Hash %ld, %ld, %ld\n", microOp.getMicroOp()->getInstruction()->getAddress(),
         //          microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
         //          physicalAddress, memorySize, producers.at(i).address, producers.at(i).size,
         //          store_hash0, store_hash1, store_hash2);
         microOp.addDependency(producers.at(i).seqnr);
         // [DISAMBIG-HAZARD] mark as memory dep
         microOp.addMemoryDependency(producers.at(i).seqnr);

         m_num_vldq_conflict ++;
         uint64_t found_st_idx;
         uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);
         if (producerSequenceNumber == INVALID_SEQNR) /* producer not found */
         {
            // fprintf (stderr, " False positive found: PC=%08lx %s: 0x%08lx, %lx\n", microOp.getMicroOp()->getInstruction()->getAddress(),
            //          microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(),
            //          physicalAddress, memorySize);
            m_num_vldq_conflict_false_positive ++;
            append_bloom_false_positive_log("BF2", microOp, physicalAddress, memorySize,
                                            producers.at(i).address, producers.at(i).size,
                                            low_bits, mid_bits, high_bits,
                                            st_low_bits, st_mid_bits, st_high_bits,
                                            store_hash0, store_hash1, store_hash2);
         }
         return;
      }
   }  
}

void MemoryDependencies::RegisterBloomFilter3 (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   const uint64_t pa_biased = physicalAddress >> m_cfg_bloom_filter_addr_lsb;
   const uint64_t total_len = m_cfg_bloom_filter_len;

   const uint64_t addr_bits = pa_biased;
   const uint64_t seed0 = 0x9e3779b97f4a7c15ULL;
   const uint64_t seed1 = 0xbf58476d1ce4e5b9ULL;
   const uint64_t seed2 = 0x94d049bb133111ebULL;

   const uint64_t load_hash0 = xor_fold_hash(stl_hash::seeded_hash(addr_bits ^ seed0), total_len);
   const uint64_t load_hash1 = xor_fold_hash(stl_hash::seeded_hash(addr_bits ^ seed1), total_len);
   const uint64_t load_hash2 = xor_fold_hash(stl_hash::seeded_hash(addr_bits ^ seed2), total_len);

   if (microOp.getMicroOp()->isFirst()) {
      bloom_filter_list.clear();
   }

   bloom_filter_list.insert (load_hash0);
   bloom_filter_list.insert (load_hash1);
   bloom_filter_list.insert (load_hash2);

   m_num_vldq_conflict_check ++;

   for(int i = producers.size() - 1; i >= 0; --i) {
      uint64_t st_pa_biased = producers.at(i).address >> m_cfg_bloom_filter_addr_lsb;
      const uint64_t st_addr_bits = st_pa_biased;
      uint64_t store_hash0 = xor_fold_hash(stl_hash::seeded_hash(st_addr_bits ^ seed0), total_len);
      uint64_t store_hash1 = xor_fold_hash(stl_hash::seeded_hash(st_addr_bits ^ seed1), total_len);
      uint64_t store_hash2 = xor_fold_hash(stl_hash::seeded_hash(st_addr_bits ^ seed2), total_len);
      if ((bloom_filter_list.find(store_hash0) != bloom_filter_list.end()) && 
          (bloom_filter_list.find(store_hash1) != bloom_filter_list.end()) && 
          (bloom_filter_list.find(store_hash2) != bloom_filter_list.end())) {
         microOp.addDependency(producers.at(i).seqnr);
         // [DISAMBIG-HAZARD] mark as memory dep
         microOp.addMemoryDependency(producers.at(i).seqnr);

         m_num_vldq_conflict ++;
         uint64_t found_st_idx;
         uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);
         if (producerSequenceNumber == INVALID_SEQNR)
         {
            m_num_vldq_conflict_false_positive ++;
            append_bloom_false_positive_log("BF3", microOp, physicalAddress, memorySize,
                                            producers.at(i).address, producers.at(i).size,
                                            addr_bits, addr_bits, addr_bits,
                                            st_addr_bits, st_addr_bits, st_addr_bits,
                                            store_hash0, store_hash1, store_hash2);
         }
         return;
      }
   }
}

// ===========================================================================
// entropy-fold Bloom hash (bloom_hash_entropy.v と等価)
//   1) 階層折りたたみ: 物理アドレス64bit -> 30bit 中間表現。
//      上位ほど情報量が少ない(エントロピー測定)ので強く畳む:
//        [15:0] -> 16bit そのまま / [31:16] -> 8bit / [47:32] -> 4bit / [63:48] -> 2bit
//      各折りたたみは stride インターリーブ XOR (例 2bit: a[62]^a[60]^.., a[63]^a[61]^..)
//   2) XOR-fold: 30bit を k 個の N(=bloom_filter_length) bit へ。STEP_i で割当を変える。
//      乗算ゼロ・XOR と配線のみ。k = bloom_filter_num_hashes。
// ===========================================================================
// ===========================================================================
// tabulation hashing : VLDQ Bloom Filter 用ハッシュ (採用版, 2026-06-22)
//   h_i(x) = T[i][0][byte0] ^ T[i][1][byte1] ^ ... ^ T[i][7][byte7]
//   T = 固定シードで初期化した乱数表 (HW では ROM)。k=6まで, 各16bit幅 (N<=12対応)。
//
// なぜ tabulation か (詳細: vector_benches/_memviz/_BLOOM_XORFOLD_INCIDENT.md):
//   - 旧 XOR-fold(線形) は HPCG の等差アドレス(x[col] 8B連続gather)の規則性を壊せず、
//     h(a)^h(b)=h(a^b) で k 個のハッシュが核を共有して従属 → k を増やしても FP が下がらず
//     実機で FP 爆発(N9で23%)。
//   - tabulation は各バイトを独立な乱数表で引く非線形ハッシュ。等差を破壊し k も独立
//     (3-independent 保証) → 実機 HPCG で FP 8.2%(旧MT)→3.2%。乗算ゼロ(表引き+XOR)。
//   - prefold(階層折りたたみ)は不要: tabulation がバイト単位で撹拌するため biased アドレスを直接使う。
// ===========================================================================
namespace tabulation_hash {
  static const unsigned KMAX = 6;
  static uint16_t TAB[KMAX][8][256];
  static bool TAB_ready = false;
  static inline void init_tab() {
     if (TAB_ready) return;
     uint64_t s = 0x9E3779B97F4A7C15ULL;   // 固定シード(決定的)
     for (unsigned i=0;i<KMAX;++i) for (unsigned j=0;j<8;++j) for (unsigned b=0;b<256;++b) {
        // splitmix64 で乱数生成
        s += 0x9E3779B97F4A7C15ULL;
        uint64_t z = s;
        z = (z ^ (z>>30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z>>27)) * 0x94D049BB133111EBULL;
        z =  z ^ (z>>31);
        TAB[i][j][b] = (uint16_t)(z & 0xFFFF);
     }
     TAB_ready = true;
  }
  // biased アドレス x を tabulation で N bit hash (i番目)。
  static inline uint64_t hash_i(uint64_t x, unsigned i, unsigned N) {
     init_tab();
     if (i >= KMAX) i = KMAX-1;
     uint64_t h = 0;
     for (unsigned j=0;j<8;++j) h ^= TAB[i][j][(x>>(8*j)) & 0xFF];
     return h & ((1ULL << N) - 1);
  }
}

// ===========================================================================
// rotate -> XOR-fold Bloom hash (tabulation の零乗算・零テーブル代替, 2026-06-23)
//   1) prefold: 物理アドレス(粒度シフト済) 64bit -> 30bit 階層折りたたみ
//        [15:0]->16bit / [31:16]->8bit / [47:32]->4bit / [63:48]->2bit
//   2) 各ハッシュ i: 30bit を ROT[i] だけ回転してから XOR-fold で N bit へ。
//   線形ハッシュ(h(a)^h(b)=h(a^b))だが、回転で等差アドレスの核(kernel)をずらすため
//   k を増やすと衝突連鎖が緩和される。占有均一性は tabulation とほぼ同等(CV~0.07,distinct)。
//   本実験の狙い: 線形ゆえの「1ヒット→全ヒット」連鎖が FP に残るかを実機で検証する。
// ===========================================================================
namespace rotate_xorfold {
  static const unsigned W = 30;                          // prefold 後のビット幅
  static const unsigned ROT[6] = {0, 7, 13, 19, 23, 29}; // ハッシュ i ごとの回転量
  static inline uint64_t fold_seg(uint64_t x, unsigned inb, unsigned segs) {
     unsigned ow = inb / segs; uint64_t o = 0;
     for (unsigned j = 0; j < ow; ++j) {
        uint64_t b = 0;
        for (unsigned s = 0; s < segs; ++s) b ^= (x >> (j + s*ow)) & 1;
        o |= b << j;
     }
     return o;
  }
  // 粒度シフト済みアドレスを 64bit -> 30bit に階層折りたたみ
  static inline uint64_t prefold(uint64_t a) {
     return (a & 0xFFFF)
          | (fold_seg((a >> 16) & 0xFFFF, 16, 2) << 16)
          | (fold_seg((a >> 32) & 0xFFFF, 16, 4) << 24)
          | (fold_seg((a >> 48) & 0xFFFF, 16, 8) << 28);
  }
  static inline uint64_t rot30(uint64_t c, unsigned r) {
     if (r == 0) return c & ((1ULL << W) - 1);
     return ((c << r) | (c >> (W - r))) & ((1ULL << W) - 1);
  }
  // 30bit comp を rotate->XOR-fold で N bit hash (i番目)
  static inline uint64_t hash_i(uint64_t comp, unsigned i, unsigned N) {
     uint64_t cc = rot30(comp, ROT[i % 6]);
     uint64_t h = 0;
     for (unsigned b = 0; b < W; ++b)
        if ((cc >> b) & 1) h ^= 1ULL << (b % N);
     return h & ((1ULL << N) - 1);
  }
}

// ===========================================================================
// per-chunk rotate -> XOR-fold (rotchunk, 2026-06-24)
//   旧 rotate_xorfold は「30bit全体を回転してから畳む」ため、回転が畳み込みの
//   剰余類分割と可換 → どのハッシュでも同じ comp ビットの組が同じバケツビットに
//   集まり kernel を共有 (k を増やしても衝突が減らない)。
//   本版は comp を N bit チャンクに分け、チャンク c をハッシュ i ごとに違う量
//   R[i][c]=(i*(c+1)) mod N だけ回してから XOR で畳む。これで XOR される
//   comp ビットの組がハッシュごとに変わり、k 個のハッシュの kernel が別々になる。
//   Python proxy(HPCG distinct addr): N10/k3 の署名衝突 100%(旧)->11.5%(本版)。
//   prefold は rotate_xorfold のものを再利用。
// ===========================================================================
namespace rotchunk_xorfold {
  static const unsigned W = 30;
  static inline unsigned rotN(unsigned x, unsigned r, unsigned N) {
     r %= N;
     if (r == 0) return x & ((1u << N) - 1);
     return ((x << r) | (x >> (N - r))) & ((1u << N) - 1);
  }
  // 30bit comp を per-chunk rotate -> XOR-fold で N bit hash (i番目)
  static inline uint64_t hash_i(uint64_t comp, unsigned i, unsigned N) {
     const unsigned nch = (W + N - 1) / N;     // N bit チャンク数 (端数切上げ)
     uint64_t h = 0;
     for (unsigned c = 0; c < nch; ++c) {
        unsigned chunk = (unsigned)((comp >> (c * N)) & ((1u << N) - 1));
        unsigned r = (i * (c + 1)) % N;        // チャンク別・ハッシュ別の回転量
        h ^= rotN(chunk, r, N);
     }
     return h & ((1ULL << N) - 1);
  }
}

// rotate->XOR-fold Bloom Filter 版 (tabulation と同 I/F, hash だけ差し替え)。
void MemoryDependencies::RegisterBloomFilterRotateXorfold (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   const unsigned N = (unsigned) m_cfg_bloom_filter_len;
   const unsigned K = (unsigned) m_cfg_bloom_filter_num_hashes;   // <=6
   const uint64_t comp = rotate_xorfold::prefold(physicalAddress >> m_cfg_bloom_filter_addr_lsb);

   if (microOp.getMicroOp()->isFirst())
      bloom_filter_list.clear();

   for (unsigned i = 0; i < K; ++i)
      bloom_filter_list.insert(rotate_xorfold::hash_i(comp, i, N));

   m_num_vldq_conflict_check++;

   for (int idx = producers.size() - 1; idx >= 0; --idx) {
      const uint64_t st_comp = rotate_xorfold::prefold(producers.at(idx).address >> m_cfg_bloom_filter_addr_lsb);
      bool all_hit = true;
      for (unsigned i = 0; i < K; ++i) {
         if (bloom_filter_list.find(rotate_xorfold::hash_i(st_comp, i, N)) == bloom_filter_list.end()) {
            all_hit = false; break;
         }
      }
      if (all_hit) {
         microOp.addDependency(producers.at(idx).seqnr);
         microOp.addMemoryDependency(producers.at(idx).seqnr);
         m_num_vldq_conflict++;
         uint64_t found_st_idx;
         uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);
         if (producerSequenceNumber == INVALID_SEQNR)   // exact では重ならない = false positive
            m_num_vldq_conflict_false_positive++;
         return;
      }
   }
}

// per-chunk rotate->XOR-fold Bloom Filter 版 (rotate_xorfold の hash_i だけ差し替え)。
//   (2026-10-30 #95) 範囲・粒度に対応。既定(span=false, unit_lsb=0)では従来と同一の挿入・照会になる。
//     登録: エントリの粒度 lsb で [addr, addr+span) にかかる単位をすべて挿入(span=false なら先頭の単位のみ)
//     照会: ストアの [address, address+span) にかかる単位のどれかで k ビットが全て立てば一致
//     影の照合: 範囲の重なりで真の依存を求め、一致したストアと比べて取りこぼしを数える(タイミング非影響)
void MemoryDependencies::RegisterBloomFilterRotchunkXorfold (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   const unsigned N = (unsigned) m_cfg_bloom_filter_len;
   const unsigned K = (unsigned) m_cfg_bloom_filter_num_hashes;   // <=6
   const uint64_t lspan = accessSpan(microOp, physicalAddress, memorySize);

   if (microOp.getMicroOp()->isFirst()) {
      flushBloomWidthHistogram();   // (2026-08-03) 直前命令の幅別 check/fp を確定
      bloom_filter_list.clear();
      const bool unit = microOp.getMicroOp()->canVecSquash();
      m_cur_bloom_lsb = (unit && m_cfg_bloom_filter_unit_lsb > 0)   ? (unsigned) m_cfg_bloom_filter_unit_lsb
                      : (!unit && m_cfg_bloom_filter_other_lsb > 0) ? (unsigned) m_cfg_bloom_filter_other_lsb
                      : (unsigned) m_cfg_bloom_filter_addr_lsb;
      m_cur_ld_kind = microOp.getMicroOp()->canVecSquash() ? 0 : 1;
      m_cur_ld_ranges.clear();
   }
   const unsigned lsb = m_cur_bloom_lsb;

   const uint64_t u_first = physicalAddress >> lsb;
   const uint64_t u_last  = m_cfg_bloom_filter_span ? (physicalAddress + lspan - 1) >> lsb : u_first;
   for (uint64_t u = u_first; u <= u_last; ++u) {
      const uint64_t comp = rotate_xorfold::prefold(u);
      for (unsigned i = 0; i < K; ++i)
         bloom_filter_list.insert(rotchunk_xorfold::hash_i(comp, i, N));
   }

   m_num_vldq_conflict_check++;
   m_num_vldq_check_kind[m_cur_ld_kind]++;
   m_cur_ld_ranges.push_back(std::make_pair(physicalAddress, lspan));
   ++m_cur_bloom_width;    // (2026-08-03) この要素アクセスを現命令の幅に計上
   ++m_cur_bloom_checks;

   // (2026-08-04) load-PC 別の check/fp 集計(predictor 予測可能性の見積り)
   const uint64_t _pc = microOp.getMicroOp()->getInstruction()->getAddress();
   m_check_by_pc[_pc]++;
   if (m_disasm_by_pc.find(_pc) == m_disasm_by_pc.end())
      m_disasm_by_pc[_pc] = microOp.getMicroOp()->getInstruction()->getDisassembly();

   // (2026-10-30 #95) 影の正確照合: 範囲が重なる最新の producer
   uint64_t true_idx = 0;
   const bool has_true = findOverlap(physicalAddress, lspan, true_idx);
   if (has_true) m_num_vldq_true_dep++;

   // 新しいストアから照会。既定は最初(最新)の一致で打ち切り、all_matches なら一致したストアすべてに依存を付ける。
   //   依存の数は MAXIMUM_NUMBER_OF_DEPENDENCIES (assert) を超えないよう、後段(vector/membar)の分を残して打ち切る。
   static const uint32_t DEP_MARGIN = 16;
   int first_idx = -1;
   bool true_matched = false;
   for (int idx = producers.size() - 1; idx >= 0; --idx) {
      if (bloomProbe(producers.at(idx), lsb, N, K)) {
         if (first_idx >= 0 && microOp.getDependenciesLength() + DEP_MARGIN >= MAXIMUM_NUMBER_OF_DEPENDENCIES) {
            m_num_vldq_dep_capped++;
            break;
         }
         microOp.addDependency(producers.at(idx).seqnr);
         microOp.addMemoryDependency(producers.at(idx).seqnr);
         if (first_idx < 0) first_idx = idx;
         if (has_true && (uint64_t) idx == true_idx) true_matched = true;
         if (!m_cfg_bloom_filter_all_matches) break;
      }
   }

   if (first_idx >= 0) {
      m_num_vldq_conflict++;
      uint64_t found_st_idx;
      uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);
      if (producerSequenceNumber == INVALID_SEQNR) {  // exact では重ならない = false positive
         m_num_vldq_conflict_false_positive++;
         ++m_cur_bloom_fp;   // (2026-08-03) 現命令(幅)の false positive を計上
         m_fp_by_pc[_pc]++;  // (2026-08-04) PC別 FP
      }
      if (!has_true) {
         m_num_vldq_fp_span++;
         // 分類: 最初に一致したストア s を、この命令がここまで登録した範囲と比べる
         const Producer &s = producers.at(first_idx);
         bool intra = false, spatial = false;
         for (const auto &r : m_cur_ld_ranges) {
            if (s.address < r.first + r.second && r.first < s.address + s.span) intra = true;
            if (shareUnit(r.first, r.second, s.address, s.span, lsb)) spatial = true;
         }
         if (intra)        m_num_vldq_fpc_intra[m_cur_ld_kind]++;
         else if (spatial) m_num_vldq_fpc_spatial[m_cur_ld_kind]++;
         else              m_num_vldq_fpc_hash[m_cur_ld_kind]++;
         m_num_vldq_fpc_store[s.kind < 3 ? s.kind : 2]++;
      }
      else if (true_matched)
         ;                                           // 重なる最新ストアに依存あり
      else if (m_cfg_bloom_filter_all_matches || (uint64_t) first_idx < true_idx)
         m_num_vldq_missed_true_dep++;               // 重なる最新ストアが一致しなかった
      else
         m_num_vldq_missed_older++;                  // より新しいストアの偽陽性一致で打ち切り
   } else if (has_true) {
      m_num_vldq_missed_true_dep++;
   }
}

// (2026-10-30 #95) 2 つの範囲が粒度 lsb の登録単位を共有するか(span=false なら各々先頭の単位のみ = 登録・照会と同じ)
bool MemoryDependencies::shareUnit(uint64_t a0, uint64_t s0, uint64_t a1, uint64_t s1, unsigned lsb) const
{
   const uint64_t f0 = a0 >> lsb, l0 = m_cfg_bloom_filter_span ? (a0 + s0 - 1) >> lsb : f0;
   const uint64_t f1 = a1 >> lsb, l1 = m_cfg_bloom_filter_span ? (a1 + s1 - 1) >> lsb : f1;
   return f0 <= l1 && f1 <= l0;
}

// (2026-10-30 #95) ストア p を粒度 lsb で照会する(span=false なら先頭の単位のみ = 従来どおり)
bool MemoryDependencies::bloomProbe(const Producer &p, unsigned lsb, unsigned N, unsigned K) const
{
   const uint64_t u_first = p.address >> lsb;
   const uint64_t u_last  = m_cfg_bloom_filter_span ? (p.address + p.span - 1) >> lsb : u_first;
   for (uint64_t u = u_first; u <= u_last; ++u) {
      const uint64_t comp = rotate_xorfold::prefold(u);
      bool all_hit = true;
      for (unsigned i = 0; i < K; ++i) {
         if (bloom_filter_list.find(rotchunk_xorfold::hash_i(comp, i, N)) == bloom_filter_list.end()) {
            all_hit = false; break;
         }
      }
      if (all_hit) return true;
   }
   return false;
}

// (2026-10-30 #95) uop の実アクセス範囲の長さ。cache-line squash で束ねた要素があればその末尾まで。
uint64_t MemoryDependencies::accessSpan(const DynamicMicroOp &microOp, uint64_t address, uint64_t size) const
{
   const uint64_t end = microOp.getSpanEnd();
   return (end > address + size) ? end - address : size;
}

// (2026-08-04) PC別 check/fp を CSV ダンプ(全区間累積・単一コア想定)。FP降順。
void MemoryDependencies::dumpFpByPc()
{
   if (m_fp_by_pc.empty() && m_check_by_pc.empty()) return;
   FILE *fp = std::fopen("vldq_fp_by_pc.csv", "w");
   if (!fp) return;
   std::fprintf(fp, "pc,checks,fps,fp_rate_pct,disasm\n");
   std::vector<std::pair<uint64_t, uint64_t>> v(m_fp_by_pc.begin(), m_fp_by_pc.end());
   std::sort(v.begin(), v.end(), [](const std::pair<uint64_t, uint64_t> &a,
                                    const std::pair<uint64_t, uint64_t> &b){ return a.second > b.second; });
   for (const auto &kv : v) {
      uint64_t pc = kv.first, fps = kv.second;
      uint64_t ck = m_check_by_pc.count(pc) ? m_check_by_pc[pc] : 0;
      double rate = ck ? 100.0 * fps / ck : 0.0;
      String dis = m_disasm_by_pc.count(pc) ? m_disasm_by_pc[pc] : String("");
      std::fprintf(fp, "0x%08lx,%lu,%lu,%.4f,%s\n", pc, ck, fps, rate, dis.c_str());
   }
   std::fclose(fp);
}

// tabulation-hash Bloom Filter によるベクトルロードのメモリ依存判定。
//   config: bloom_filter_length=N(=log2 m) / bloom_filter_num_hashes=k(<=6) / bloom_filter_addr_lsb(粒度)
//   1 ベクトルロード(isFirst でクリア)の全要素を k ハッシュで bloom に挿入し、
//   in-flight store(producers) の k ハッシュが全て立っていれば依存ありと判定。
//   exact アドレスで重ならなければ false positive としてカウント。
void MemoryDependencies::RegisterBloomFilterTabulation (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize)
{
   const unsigned N = (unsigned) m_cfg_bloom_filter_len;
   const unsigned K = (unsigned) m_cfg_bloom_filter_num_hashes;   // <=6
   // tabulation はアドレスのバイトを直接表引きで撹拌するため、粒度シフトのみ(prefold 不要)
   const uint64_t comp = physicalAddress >> m_cfg_bloom_filter_addr_lsb;

   if (microOp.getMicroOp()->isFirst())
      bloom_filter_list.clear();

   for (unsigned i = 0; i < K; ++i)
      bloom_filter_list.insert(tabulation_hash::hash_i(comp, i, N));

   m_num_vldq_conflict_check++;

   for (int idx = producers.size() - 1; idx >= 0; --idx) {
      const uint64_t st_comp = producers.at(idx).address >> m_cfg_bloom_filter_addr_lsb;
      bool all_hit = true;
      for (unsigned i = 0; i < K; ++i) {
         if (bloom_filter_list.find(tabulation_hash::hash_i(st_comp, i, N)) == bloom_filter_list.end()) {
            all_hit = false; break;
         }
      }
      if (all_hit) {
         microOp.addDependency(producers.at(idx).seqnr);
         microOp.addMemoryDependency(producers.at(idx).seqnr);
         m_num_vldq_conflict++;
         uint64_t found_st_idx;
         uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);
         if (producerSequenceNumber == INVALID_SEQNR)   // exact では重ならない = false positive
            m_num_vldq_conflict_false_positive++;
         return;
      }
   }
}

void MemoryDependencies::setDependencies(DynamicMicroOp &microOp, uint64_t lowestValidSequenceNumber, uint64_t first_uop_seqnum)
{
   // Remove all entries that are now below lowestValidSequenceNumber
   clean(lowestValidSequenceNumber);

   if (microOp.getMicroOp()->isLoad())
   {
      uint64_t physicalAddress = microOp.getLoadAccess().phys;
      uint64_t memorySize = microOp.getMicroOp()->getMemoryAccessSize();

      if (m_cfg_bloom_filter && microOp.getMicroOp()->isVector()) {
         if (m_cfg_bloom_filter_hash == "rotate_xorfold")
            RegisterBloomFilterRotateXorfold(microOp, physicalAddress, memorySize);
         else if (m_cfg_bloom_filter_hash == "rotchunk_xorfold")
            RegisterBloomFilterRotchunkXorfold(microOp, physicalAddress, memorySize);
         else
            RegisterBloomFilterTabulation(microOp, physicalAddress, memorySize);
      } else {
         if (microOp.getMicroOp()->isVector()) {
            // if (m_cfg_vldq_merge) {
            //    mergeVLDQAddress(microOp, physicalAddress, memorySize);
            // } 
            if (m_cfg_vldq_merge) {
               if (microOp.isFirst()) {
                  vldq_slots_used.assign(m_vldq_merge_slots, false);
               }
               mergeVLDQAddressMultiSlot(microOp, physicalAddress, memorySize);
            }

         }

         uint64_t found_st_idx;
         uint64_t producerSequenceNumber = find(physicalAddress, memorySize, found_st_idx);

         // (2026-10-30 #95) 影の正確照合と、memdep_exact_span による範囲照合
         {
            const uint64_t lspan = accessSpan(microOp, physicalAddress, memorySize);
            uint64_t true_idx = 0;
            const bool has_true = findOverlap(physicalAddress, lspan, true_idx);
            if (has_true) {
               m_num_memdep_true_dep++;
               if (producerSequenceNumber == INVALID_SEQNR || found_st_idx < true_idx)
                  m_num_memdep_missed_true_dep++;
            }
            if (m_cfg_memdep_exact_span) {
               producerSequenceNumber = has_true ? producers.at(true_idx).seqnr : INVALID_SEQNR;
               found_st_idx = true_idx;
            }
         }

         if (producerSequenceNumber != INVALID_SEQNR) /* producer found */
         {
            // fprintf (stderr, "  Producer found: PC=%08lx %s: 0x%08lx, %lx -> 0x%08lx, %lx\n", microOp.getMicroOp()->getInstruction()->getAddress(),
            //          microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
            //          physicalAddress, memorySize, producers.at(found_st_idx).address, producers.at(found_st_idx).size);
            microOp.addDependency(producerSequenceNumber);
            // [DISAMBIG-HAZARD] also tag this as a memory dep so RobTimer
            // can detect "load gated only by mem dep" (would-flush) cases.
            microOp.addMemoryDependency(producerSequenceNumber);
         }
      }

      if ((membar != INVALID_SEQNR) && (membar > lowestValidSequenceNumber))
      {
         microOp.addDependency(membar);
      }

      // [MEMTRACE] load を記録 (exact find で真の衝突=store と同一アドレスかを判定)
      if (FILE *mf = memtrace_get()) {
         uint64_t idx = 0;
         uint64_t prod = find(physicalAddress, memorySize, idx);
         int conf = (prod != INVALID_SEQNR) ? 1 : 0;
         uint64_t spa = conf ? producers.at(idx).address : 0;
         std::fprintf(mf, "L,%lu,%lx,%lx,%lu,%d,%d,%lx\n",
                      (unsigned long)microOp.getSequenceNumber(),
                      (unsigned long)microOp.getMicroOp()->getInstruction()->getAddress(),
                      (unsigned long)physicalAddress, (unsigned long)memorySize,
                      microOp.getMicroOp()->isVector() ? 1 : 0, conf, (unsigned long)spa);
      }
   }
   else if (microOp.getMicroOp()->isStore())
   {
      uint64_t physicalAddress = microOp.getStoreAccess().phys;
      uint64_t memorySize = microOp.getMicroOp()->getMemoryAccessSize();
      // [MEMTRACE] store を記録
      if (FILE *mf = memtrace_get()) {
         std::fprintf(mf, "S,%lu,%lx,%lx,%lu,%d,,\n",
                      (unsigned long)microOp.getSequenceNumber(),
                      (unsigned long)microOp.getMicroOp()->getInstruction()->getAddress(),
                      (unsigned long)physicalAddress, (unsigned long)memorySize,
                      microOp.getMicroOp()->isVector() ? 1 : 0);
      }
      // if (microOp.getMicroOp()->isVector()) {
      //   physicalAddress &= ~(m_l1d_block_size-1);
      //   // memorySize = m_l1d_block_size;
      //   memorySize = m_vlen / 8;
      // }
      add(microOp.getSequenceNumber(), physicalAddress, memorySize,
          accessSpan(microOp, physicalAddress, memorySize),   // (2026-10-30 #95) 範囲も保持
          !microOp.getMicroOp()->isVector() ? 0u : (microOp.getMicroOp()->canVecSquash() ? 1u : 2u));
      // fprintf (stderr, "Store Register: PC=0x%08lx %s: 0x%08lx, %lx\n", microOp.getMicroOp()->getInstruction()->getAddress(),
      //          microOp.getMicroOp()->getInstruction()->getDisassembly().c_str(), 
      //                   physicalAddress, memorySize);

      // Stores are also dependent on membars
      if ((membar != INVALID_SEQNR) && (membar > lowestValidSequenceNumber))
      {
         microOp.addDependency(membar);
      }

   }
   else if (microOp.getMicroOp()->isMemBarrier())
   {
      // And membars are dependent on previous membars
      if ((membar != INVALID_SEQNR) && (membar > lowestValidSequenceNumber))
      {
         microOp.addDependency(membar);
      }

      // Actual MFENCE instruction
      // All new instructions will have higher sequence numbers
      // Therefore, this will remain sorted
      membar = microOp.getSequenceNumber();
   }
}

void MemoryDependencies::add(uint64_t sequenceNumber, uint64_t address, uint64_t size, uint64_t span, unsigned kind)
{
   Producer producer = {sequenceNumber, address, size, span, kind};
   producers.push(producer);
}

// (2026-10-30 #95) [address, address+span) と範囲が重なる最新の producer
bool MemoryDependencies::findOverlap(uint64_t address, uint64_t span, uint64_t &index)
{
   for (int i = producers.size() - 1; i >= 0; --i) {
      const Producer &p = producers.at(i);
      if (p.address < address + span && address < p.address + p.span) {
         index = i;
         return true;
      }
   }
   return false;
}

uint64_t MemoryDependencies::find(uint64_t address, uint64_t size, uint64_t &index)
{
   // There may be multiple entries with the same address, we want the latest one so traverse list in reverse order
   for(int i = producers.size() - 1; i >= 0; --i)
     if ((producers.at(i).address & ~(size-1)) == (address & ~(size-1))) {
         index = i;
         return producers.at(i).seqnr;
     }
   return INVALID_SEQNR;
}

void MemoryDependencies::update(uint64_t sequenceNumber, uint64_t address, uint64_t size)
{
   // There may be multiple entries with the same address, we want the latest one so traverse list in reverse order
   for(int i = producers.size() - 1; i >= 0; --i) {
      if (producers.at(i).seqnr == sequenceNumber) {
         producers.at(i).address = address;
         producers.at(i).size = size;
         producers.at(i).span = size;   // (2026-10-30 #95)
      }
   }
}


void MemoryDependencies::findAddress(uint64_t seqNumber,
                                     uint64_t &address,
                                     uint64_t &size)
{
   address = INVALID_SEQNR;
   for(int i = producers.size() - 1; i >= 0; --i) {
      if (producers.at(i).seqnr == seqNumber) {
         address = producers.at(i).address;
         size = producers.at(i).size;
      }
   }
   return;
}


void MemoryDependencies::clean(uint64_t lowestValidSequenceNumber)
{
   while(!producers.empty() && producers.front().seqnr < lowestValidSequenceNumber)
      producers.pop();
}

void MemoryDependencies::clear()
{
   while(!producers.empty())
      producers.pop();
   membar = INVALID_SEQNR;
}
