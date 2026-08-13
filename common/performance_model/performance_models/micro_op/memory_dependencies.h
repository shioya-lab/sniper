#ifndef __MEMORY_DEPENDENCIES_H
#define __MEMORY_DEPENDENCIES_H

#include <string>
#include <unordered_map>
#include "fixed_types.h"
#include "circular_queue.h"
#include "dynamic_micro_op.h"
#include "config.hpp"
#include "instruction.h"

class MemoryDependencies
{
   private:
   bool m_gather_scatter_merge;
   bool m_cfg_vldq_merge;
   unsigned int m_vldq_merge_slots;
   bool m_cfg_bloom_filter;
   uint64_t m_cfg_bloom_filter_len;
   uint64_t m_cfg_bloom_filter_addr_lsb;
   uint64_t m_cfg_bloom_filter_num_hashes;   // k: ハッシュ個数 (entropy-fold 版で使用)
   String m_cfg_bloom_filter_hash;           // "tabulation"(既定) | "rotate_xorfold"
   
   UInt64 m_l1d_block_size;
   UInt64 m_vlen;

   UInt64 m_num_vldq_conflict_check = 0;
   UInt64 m_num_vldq_conflict = 0;
   UInt64 m_num_vldq_conflict_false_positive = 0;

   // (2026-08-03) gather幅別 FP 計装: 1命令(=1 VLDQエントリ)が bloom に挿入した要素数(幅W)
   //   ごとに check / false-positive を集計。命令境界(isFirst)で直前命令ぶんを確定(flush)。
   //   幅W = isFirst クリアから次クリアまでの Register 呼び出し回数 = 1命令のメモリアクセス数。
   static const unsigned BLOOM_WIDTH_MAX = 64;   // これを超える幅は BLOOM_WIDTH_MAX に丸め(overflow)
   UInt64   m_bloom_check_by_width[BLOOM_WIDTH_MAX + 1] = {0};
   UInt64   m_bloom_fp_by_width[BLOOM_WIDTH_MAX + 1] = {0};
   unsigned m_cur_bloom_width = 0;    // 集計中命令が挿入した要素数
   UInt64   m_cur_bloom_checks = 0;   // 同 check 数
   UInt64   m_cur_bloom_fp = 0;       // 同 false-positive 数
   void flushBloomWidthHistogram();   // 直前命令の累積を幅バケットへ確定しリセット

   // (2026-08-04) FP の load-PC 集中度計測: PC別の check/fp を集計し、デストラクタで
   //   vldq_fp_by_pc.csv にダンプ(全区間・単一コア想定)。predictor 予測可能性の見積り用。
   std::unordered_map<uint64_t, uint64_t> m_check_by_pc;
   std::unordered_map<uint64_t, uint64_t> m_fp_by_pc;
   std::unordered_map<uint64_t, String> m_disasm_by_pc;
   void dumpFpByPc();
   void resetFpByPc() { m_check_by_pc.clear(); m_fp_by_pc.clear(); m_disasm_by_pc.clear(); }

   public:
   // ROI_BEGIN でリセット→ROI_END でダンプ = ROI区間限定の PC別 FP 集中度
   static SInt64 hookRoiBeginFp(UInt64 object, UInt64) {
      ((MemoryDependencies*)object)->resetFpByPc(); return 0;
   }
   static SInt64 hookRoiEndFp(UInt64 object, UInt64) {
      ((MemoryDependencies*)object)->dumpFpByPc(); return 0;
   }
   private:

  struct Producer
      {
         uint64_t seqnr;
         uint64_t address;
         uint64_t size;
      };
      // List of all active writers, ordered by sequence number
      // This makes it easy to remove old entries, just compare the front of the queue with lowestValidSequenceNumber
      // Finding the latest producer is a linear search, starting from the tail (there may be multiple entries
      // with the same address, we want the latest one).
      // Maximum number of entries is the number of instructions in the ROB, actual number of entries equals
      // the number of writes in the ROB which is usually not larger than around 20.
      // More fancy data structures, such as an underdered_map keyed on address, have a much higher overhead on insertion
      // and put significant pressure on malloc()/free(), and are therefore not recommended.
      CircularQueue<Producer> producers;
      uint64_t membar;

      void add(uint64_t sequenceNumber, uint64_t address, uint64_t size);
      uint64_t find(uint64_t address, uint64_t size, uint64_t &index);
      void clean(uint64_t lowestValidSequenceNumber);
      void update(uint64_t sequenceNumber, uint64_t address, uint64_t size);

      void findAddress(UInt64 seqNumber, UInt64 &address, UInt64 &size);

      // uint64_t vldq_base_address = 0;
      // uint64_t vldq_base_size    = 0;
      // uint64_t vldq_base_mask    = 0;
      
      std::vector<uint64_t> vldq_base_addresses;
      std::vector<uint64_t> vldq_base_sizes;
      std::vector<uint64_t> vldq_base_masks;
      std::vector<bool>     vldq_slots_used;

      // Bloom Filter向けの実装
      std::set<uint64_t> bloom_filter_list;

   public:
      MemoryDependencies();
      ~MemoryDependencies();

      void setDependencies(DynamicMicroOp &microOp, uint64_t lowestValidSequenceNumber, uint64_t first_uop_seqnum = INVALID_SEQNR);
      void clear();

      void mergeVLDQAddress(DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);
      void mergeVLDQAddressMultiSlot(DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);

      // ---- 旧版 (未使用, 過去比較・再現用に保持) ----
      //   RegisterBloomFilter   : 旧3ハッシュ (std::hash恒等 / 弱LCG / mt19937)
      //   RegisterBloomFilter2/3: region分割等の試作。いずれも setDependencies からは呼ばれない。
      void RegisterBloomFilter (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);
      void RegisterBloomFilter2 (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);
      void RegisterBloomFilter3 (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);
      // ---- 採用版 ---- tabulation hashing (乗算なし, 等差アドレス破壊, k独立)。setDependencies から使用。
      void RegisterBloomFilterTabulation (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);
      // ---- 比較版 ---- rotate->XOR-fold (零乗算・零テーブル, 線形)。bloom_filter_hash=rotate_xorfold で使用。
      void RegisterBloomFilterRotateXorfold (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);
      // ---- 比較版 ---- per-chunk rotate->XOR-fold (チャンク別回転でkernel分離)。bloom_filter_hash=rotchunk_xorfold。
      void RegisterBloomFilterRotchunkXorfold (DynamicMicroOp &microOp, uint64_t &physicalAddress, uint64_t &memorySize);

   private:
      // 最小の2のべき乗を返す（例: 130 -> 256）
      uint64_t roundup_power2(uint64_t x) {
         if (x == 0) return 1;
         x--;
         x |= x >> 1;
         x |= x >> 2;
         x |= x >> 4;
         x |= x >> 8;
         x |= x >> 16;
         x |= x >> 32;  // 64bit対応
         return x + 1;
      }

      void calculate_aligned_base_and_power2_size(uint64_t A, uint64_t Asize,
                                                uint64_t B, uint64_t Bsize,
                                                uint64_t *base, uint64_t *size) {
         uint64_t start = (A < B) ? A : B;
         uint64_t end = (A + Asize > B + Bsize) ? (A + Asize) : (B + Bsize);

         uint64_t range = end - start;
         uint64_t access_size = roundup_power2(range);

         // start を access_size にアライン
         *base = start & ~(access_size - 1);
         // 再計算：base から access_size が end をカバーしていない場合、サイズを2倍にする
         while (*base + access_size < end) {
            access_size <<= 1;
            *base = start & ~(access_size - 1);
         }

         *size = access_size;
      }

};

#endif /* __MEMORY_DEPENDENCIES_H */
