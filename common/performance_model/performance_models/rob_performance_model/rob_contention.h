/*
 * This file is covered under the Interval Academic License, see LICENCE.academic
 */

#ifndef __ROB_CONTENTION_H
#define __ROB_CONTENTION_H

#include "micro_op.h"

class Core;
class CoreModel;
class DynamicMicroOp;

class RobContention {
   public:
      static RobContention* createRobContentionModel(Core *core, const CoreModel *core_model);

      virtual void initCycle(SubsecondTime now) = 0;
      virtual bool tryIssue(const DynamicMicroOp &uop) = 0;
      virtual bool tryPreload () = 0;
      virtual bool noMore() { return false; } // Optimization: all resources used, nothing more can be issued this cycle
      virtual void doIssue(DynamicMicroOp &uop) = 0;

      virtual void setvl(size_t vl) = 0;
      virtual void setvtype(size_t vsize, size_t vlmul) = 0;
      virtual SubsecondTime get_vecmem_used_until() = 0;
      // (2026-07-30) util_gate 用: 実占有モデルから積算した vec-mem / vec-arith ポート busy 累積(cyc)。
      //   命令あたりでなく uop あたりの実占有(doIssue で加算)。既定 0(未対応モデル)。
      virtual UInt64 getVecMemBusyCyc()   const { return 0; }
      virtual UInt64 getVecArithBusyCyc() const { return 0; }
};

#endif // __ROB_CONTENTION_H
