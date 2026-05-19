#include <cstdio>
#include <stdint.h>
#include <stdint.h>
#include <functional>
#include <random>
#include "memory_dependencies.h"
#include "dynamic_micro_op.h"
#include "stats.h"

MemoryDependencies::MemoryDependencies()
    : m_gather_scatter_merge(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/gather_scatter_merge", 0)),
      m_cfg_vldq_merge (Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/vldq_merge", 0)),
      m_vldq_merge_slots (Sim()->getCfg()->getInt("perf_model/core/rob_timer/vldq_merge_slots")),
      m_cfg_bloom_filter(Sim()->getCfg()->getBoolArray("perf_model/core/rob_timer/bloom_filter", 0)),
      m_cfg_bloom_filter_len (Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_length")),
      m_cfg_bloom_filter_addr_lsb (Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_addr_lsb")),
      m_l1d_block_size(Sim()->getCfg()->getInt("perf_model/l1_dcache/cache_block_size")),
      m_vlen(Sim()->getCfg()->getInt("general/vlen")),
      producers(Sim()->getCfg()->getInt("perf_model/core/interval_timer/window_size")) // Maximum size should be one ROB worth of instructions
{
   clear();

   registerStatsMetric("memory_access", 0, "num_vldq_conflict_check", &m_num_vldq_conflict_check);
   registerStatsMetric("memory_access", 0, "num_vldq_conflict",       &m_num_vldq_conflict);
   registerStatsMetric("memory_access", 0, "num_vldq_conflict_false_positive", &m_num_vldq_conflict_false_positive);

}

MemoryDependencies::~MemoryDependencies()
{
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


void MemoryDependencies::setDependencies(DynamicMicroOp &microOp, uint64_t lowestValidSequenceNumber, uint64_t first_uop_seqnum)
{
   // Remove all entries that are now below lowestValidSequenceNumber
   clean(lowestValidSequenceNumber);

   if (microOp.getMicroOp()->isLoad())
   {
      uint64_t physicalAddress = microOp.getLoadAccess().phys;
      uint64_t memorySize = microOp.getMicroOp()->getMemoryAccessSize();

      if (m_cfg_bloom_filter && microOp.getMicroOp()->isVector()) {
         RegisterBloomFilter3(microOp, physicalAddress, memorySize);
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
   }
   else if (microOp.getMicroOp()->isStore())
   {
      uint64_t physicalAddress = microOp.getStoreAccess().phys;
      uint64_t memorySize = microOp.getMicroOp()->getMemoryAccessSize();
      // if (microOp.getMicroOp()->isVector()) {
      //   physicalAddress &= ~(m_l1d_block_size-1);
      //   // memorySize = m_l1d_block_size;
      //   memorySize = m_vlen / 8;
      // }
      add(microOp.getSequenceNumber(), physicalAddress, memorySize);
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

void MemoryDependencies::add(uint64_t sequenceNumber, uint64_t address, uint64_t size)
{
   Producer producer = {sequenceNumber, address, size};
   producers.push(producer);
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
