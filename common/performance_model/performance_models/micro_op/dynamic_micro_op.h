#ifndef __DYNAMIC_MICRO_OP_INFO_H
#define __DYNAMIC_MICRO_OP_INFO_H

#include "fixed_types.h"
#include "allocator.h"
#include "subsecond_time.h"
#include "memory_access.h"
#include "micro_op.h"
#include "hit_where.h"
#include "allocator.h"

#include <vector>

class CoreModel;

class DynamicMicroOp
{
   private:
      const MicroOp *m_uop;
      const CoreModel *m_core_model;

      // architecture-independent information
      const SubsecondTime m_period;

      /** The sequence number of the microOperation. Unique (per thread) ! */
      uint64_t sequenceNumber;
   /** The sequence number of the first microOp of the instruction. */
   uint64_t instructionSequenceNumber;

      /** The address is valid for UOP_LOAD and UOP_STORE, it contains the load or store address. */
      Memory::Access address;

      /** The microop has been squashed */
      bool squashed;

      /** For Vector, this request can be skiped due to preivous instruction merged **/
      bool m_mem_access_merge;

      /** Initially copied from MicroOp, but can be changed by removeDependency */
      uint32_t intraInstructionDependencies;
      /** Initially copied from MicroOp, but can be changed in case of squashing */
      uint32_t microOpTypeOffset;
      /** Used in doSquashing. Contains number of squashed preceding uops of the instruction*/
      uint32_t squashedCount;
      /** This field contains the length of the dependencies array. */
      uint32_t dependenciesLength;
      /** This array contains the dependencies. The uint64_t stored in the array is the sequenceNumber of the dependency. */
      uint64_t    dependencies[MAXIMUM_NUMBER_OF_DEPENDENCIES];

      /** This field contains the length of the register dependencies array. */
      uint32_t regDependenciesLength;
      /** This array contains the dependencies. The uint64_t stored in the array is the sequenceNumber of the dependency. */
      uint64_t reg_dependencies[MAXIMUM_NUMBER_OF_DEPENDENCIES];

      /** These dependencies are released only when target instruction is committed. */
  public:
      enum lpiq_t
      {
         RESOLVED,
         // NONE,
         RESREG,  // 予約レジスタの再利用を予約
         TRANSREG,  // 物理レジスタから予約レジスタの転向を予約
         CHAIN,
         SQ
      };
  private:
      lpiq_t m_wfifo_wait_reason;

      /** The latency of the instruction. */
      uint32_t execLatency;

      /** Did a jump occur after this instruction ? */
      bool branchTaken;
      /** Is branch mispredicted ? Only for UOP_EXECUTE and branches. */
      bool branchMispredicted;
      /** Branch target address */
      IntPtr branchTargetAddress;

      HitWhere::where_t dCacheHitWhere;
      HitWhere::where_t iCacheHitWhere;
      uint32_t iCacheLatency;

      bool m_forceLongLatencyLoad;

      /** These first/last flags are needed in case of squashing, as long as squashed uop doesn't go to rob
          and we can't use first/last flags of m_uop in such a cases.*/
      /** This microOp is the first microOp of the instruction. */
      bool first;
      /** This microOp is the last microOp of the instruction. */
      bool last;

      // architecture-specific information to be defined in derived classes

      bool is_virtually_issued;

      uint32_t mergedInstCount;

      const uint8_t m_vector_issue_times_max;

      bool preload_done;
      uint64_t initial_intraInstructionDependencies;
      uint64_t initial_dependenciesLength;
      uint64_t initial_dependencies[MAXIMUM_NUMBER_OF_DEPENDENCIES];

      bool reserve_inst;
      bool strong_priority_inst;

      bool m_is_in_lpiq;

      UInt64 memMaxLatency;

      bool m_register_allocated;

      // [DISAMBIG-HAZARD] memory dependencies on older stores at matching
      // addresses. Stored separately from `dependencies[]` so RobTimer can
      // distinguish a load that was waiting only on a memory dep (i.e. would
      // have caused a memory-disambiguation flush if speculatively issued).
      std::vector<uint64_t> m_mem_dep_seqnrs;
   public:

      DynamicMicroOp(const MicroOp *uop, const CoreModel *core_model, ComponentPeriod period);
      virtual ~DynamicMicroOp();

      template<typename T> static T* alloc(Allocator *alloc, const MicroOp *uop, const CoreModel *core_model, ComponentPeriod period)
      {
         void *ptr = alloc->alloc(sizeof(T));
         T *t = new(ptr) T(uop, core_model, period);
         return t;
      }
      static void operator delete(void* ptr) { Allocator::dealloc(ptr); }

      const MicroOp *getMicroOp() const { return m_uop; }

      template<typename T> const T* getCoreSpecificInfo() const {
         const T *ptr = dynamic_cast<const T*>(this);
         LOG_ASSERT_ERROR(ptr != NULL, "DynamicMicroOp of the wrong type: expected %s, got %s", /*T::getType()*/"???", this->getType());
         return ptr;
      }

      // Mark this micro-op as squashed so it will be ignored in further pipeline stages
      void squash(std::vector<DynamicMicroOp*>* array = NULL);
      bool isSquashed() { return squashed; }

      void setMemAccessMerge () { m_mem_access_merge = true; }
      bool getMemAccessMerge () { return m_mem_access_merge; }

      uint32_t getDependenciesLength() const { return this->intraInstructionDependencies + this->dependenciesLength; }
      uint64_t getDependency(uint32_t index) const;
      void addDependency(uint64_t sequenceNumber);
      void removeDependency(uint64_t sequenceNumber);

      // [DISAMBIG-HAZARD] memory dependencies on older stores at matching
      // addresses. Tracked separately from the unified `dependencies` list so
      // RobTimer can distinguish "register dep was the bottleneck" from
      // "memory dep was the bottleneck" -- the latter corresponds to a load
      // that would have been flushed if speculatively issued in real HW.
      void addMemoryDependency(uint64_t sequenceNumber) { m_mem_dep_seqnrs.push_back(sequenceNumber); }
      uint32_t getNumMemoryDependencies() const { return m_mem_dep_seqnrs.size(); }
      uint64_t getMemoryDependency(uint32_t index) const { return m_mem_dep_seqnrs.at(index); }

      uint32_t getInitialDependenciesLength() const { return this->initial_intraInstructionDependencies + this->initial_dependenciesLength; }
      uint64_t getInitialDependency(uint32_t index) const;

      // オペランドの解決のみを判定するために，もう一つdependency listを作った
      void addRegDependency(uint64_t sequenceNumber);
      void removeRegDependency(uint64_t sequenceNumber);
      uint64_t getRegDependency(uint32_t index) const { return dependencies[index]; }
      uint32_t getRegDependenciesLength() const { return this->regDependenciesLength; }

      void setCommitDependency(lpiq_t reason) { m_wfifo_wait_reason = reason; }
      void removeCommitDependency() { m_wfifo_wait_reason = lpiq_t::RESOLVED; }
      // bool hasCommitDependency() { return m_wfifo_wait_reason != lpiq_t::RESOLVED; }
      lpiq_t getCommitDependency() { return m_wfifo_wait_reason; }

      void setReserveInst () {
         // LOG_ASSERT_ERROR(!this->strong_priority_inst, "strong_priority_inst is already set");
         this->strong_priority_inst = false;
         this->reserve_inst = true;
      }
      bool isReserveInst () { return this->reserve_inst; }

      void setStrongPriorityInst () {
         LOG_ASSERT_ERROR(!this->reserve_inst, "reserve_inst is already set");
         this->strong_priority_inst = true;
      }
      bool isStrongPriorityInst () { return this->strong_priority_inst; }

      bool isNormalInst () { return !isReserveInst() && !isStrongPriorityInst(); }

      bool isUseNormalRegisterGroup () {
         // (乙, 2026-07-07): in-order(reserve)は rename 物理レジスタを確保しない(load 含む)。
         // 甲の回避策(reserve vec load を normal 群へ強制)は撤廃。会計は「in-order=確保0・計上0」に統一する。
         return isNormalInst() || isStrongPriorityInst();
      }
      bool isUseReserveRegisterGroup () { return !isUseNormalRegisterGroup(); }

      // item(A-fix, 2026-07-07): 確保時に決めた「first uop が normal 群=実レジスタを確保したか」を
      // 全 uop へ記録し、alloc/release/再カウントをこの値に一元化する。多uop 命令で firing により
      // first/last の reserve 状態が食い違っても(alloc=first / release=last)会計が +1 drift しない。
      // reserve 状態(スケジューリング)は変えず、レジスタ会計のみ整合させる。
      bool m_vec_normal_at_alloc = false;
      void setVecNormalAtAlloc(bool v) { m_vec_normal_at_alloc = v; }
      bool getVecNormalAtAlloc() { return m_vec_normal_at_alloc; }

      // (2026-11-16 loadmatch) Bloom 検査の結果を uop に記録 (計数専用, タイミング非影響)
      bool m_bloom_match = false;   // この uop の検査で Bloom が一致した
      bool m_bloom_true  = false;   // 一致のうち exact でも重なった (真の衝突)
      void setBloomMatch(bool is_true) { m_bloom_match = true; if (is_true) m_bloom_true = true; }
      bool getBloomMatch() const { return m_bloom_match; }
      bool getBloomTrue()  const { return m_bloom_true; }

      inline void setLPIQ () { this->m_is_in_lpiq = true; }
      inline void unsetLPIQ () { this->m_is_in_lpiq = false; }
      inline bool isInLPIQ () { return this->m_is_in_lpiq; }

      uint32_t getIntraInstrDependenciesLength() const { return this->intraInstructionDependencies; }
      void setIntraInstrDependenciesLength(uint32_t deps) { intraInstructionDependencies = deps;}

      uint32_t getMicroOpTypeOffset() const { return microOpTypeOffset; }
      void setMicroOpTypeOffset(uint32_t offset) { microOpTypeOffset = offset; }

      uint32_t getSquashedCount() const { return squashedCount; }
      void setSquashedCount(uint32_t count) { squashedCount = count; }

      void setFirst(bool _first) { first = _first; }
      bool isFirst() const { return first; }

      void setLast(bool _last) { last = _last; }
      bool isLast() const { return last; }

      bool isBranchTaken() const { LOG_ASSERT_ERROR(m_uop->isBranch(), "Expected a branch instruction."); return this->branchTaken; }
      void setBranchTaken(bool _branch_taken) { LOG_ASSERT_ERROR(m_uop->isBranch(), "Expected a branch instruction."); branchTaken = _branch_taken; }
      bool isBranchMispredicted() const { LOG_ASSERT_ERROR(m_uop->isBranch(), "Expected a branch instruction."); return this->branchMispredicted; }
      void setBranchMispredicted(bool mispredicted) { this->branchMispredicted = mispredicted; }
      IntPtr getBranchTarget() const { LOG_ASSERT_ERROR(m_uop->isBranch(), "Expected a branch instruction."); return this->branchTargetAddress; }
      void setBranchTarget(IntPtr address) { this->branchTargetAddress = address; }

      const Memory::Access& getLoadAccess() const;
      bool isLongLatencyLoad() const;
      const Memory::Access& getStoreAccess() const;

      uint32_t getExecLatency() const { return this->execLatency; }
      void setExecLatency(uint32_t latency) { this->execLatency = latency; }

      uint64_t getSequenceNumber() const { return this->sequenceNumber; }
      void setSequenceNumber(uint64_t number) { this->sequenceNumber = number; }
      uint64_t getInstructionSequenceNumber() const { return this->instructionSequenceNumber; }
      void setInstructionSequenceNumber(uint64_t number) { this->instructionSequenceNumber = number; }

      HitWhere::where_t getDCacheHitWhere() const { return dCacheHitWhere; }
      void setDCacheHitWhere(HitWhere::where_t _hitWhere) { dCacheHitWhere = _hitWhere; }

      HitWhere::where_t getICacheHitWhere() const { return iCacheHitWhere; }
      void setICacheHitWhere(HitWhere::where_t _hitWhere) { iCacheHitWhere = _hitWhere; }

      uint32_t getICacheLatency() const {
        return iCacheLatency;
      }
      void setICacheLatency(uint32_t _latency) {
        iCacheLatency = _latency;
      };

      UInt64 getMemMaxLatency() const { return this->memMaxLatency; }
      void setMemMaxLatency(uint32_t latency) { this->memMaxLatency = latency; }

      bool m_is_cache_hit_last = true;  // この変数はlastの要素のみ有効
      // 全てのuopがHitであるときだけHitとなるように
      void setCacheLastHitAnd (bool hit) {
         // LOG_ASSERT_ERROR (this->isLast(), "this value should be read / write only last element");
         m_is_cache_hit_last &= hit;
      }
      inline bool getCacheLastHitAnd () { return m_is_cache_hit_last; }

      // reserve(PRAVE)の miss 検出用: L2 ヒットまでを Hit とみなす純 hit_where 信号 (2026-07-07, item(A))。
      // latency ではなく hit_where ベースなので待ち行列(queue_model)の影響を受けない。
      // 全 sub-access が L1/L2 ヒットのときだけ Hit (&= で累積)。last 要素で読む。
      bool m_is_cache_hit_within_l2 = true;
      void setCacheHitWithinL2And (bool hit) { m_is_cache_hit_within_l2 &= hit; }
      inline bool getCacheHitWithinL2And () { return m_is_cache_hit_within_l2; }

      void setAddress(const Memory::Access& loadAccess) { this->address = loadAccess; }
      const Memory::Access& getAddress(void) const { return this->address; }

      void setForceLongLatencyLoad(bool forceLLL) { m_forceLongLatencyLoad = forceLLL; }

      SubsecondTime getPeriod() const { LOG_ASSERT_ERROR(m_period != SubsecondTime::Zero(), "MicroOp Period is == SubsecondTime::Zero()"); return m_period; }

      void setVirtuallyIssued() { is_virtually_issued = true; }
      bool isVirtuallyIssued() { return is_virtually_issued; }

      uint8_t getVectorIssueMax() { return m_vector_issue_times_max; }

      void incrMergedInst() { this->mergedInstCount++; }
      uint32_t getNumMergedInst() const { return this->mergedInstCount; }

      // More dynamic, architecture-dependent information to be defined by derived classes
      virtual const char* getType() const = 0; // Make this class pure virtual

      void setPreloadDone() { preload_done = true; }
      bool isPreloadDone() { return preload_done; }

      void backupInitialDependencies();
      void rollbackDependencies(uint64_t sequenceNumber);

      inline void setRegisterAllocated () { this->m_register_allocated = true; }
      inline bool getRegisterAllocated () { return m_register_allocated; }
};

#endif // __DYNAMIC_MICRO_OP_INFO_H
