#include "register_dependencies.h"
#include "dynamic_micro_op.h"

RegisterDependencies::RegisterDependencies()
{
   clear();
}

void RegisterDependencies::setDependencies(DynamicMicroOp& microOp, uint64_t lowestValidSequenceNumber)
{
   // Create the dependencies for the microOp
   for(uint32_t i = 0; i < microOp.getMicroOp()->getSourceRegistersLength(); i++)
   {
      dl::Decoder::decoder_reg sourceRegister = microOp.getMicroOp()->getSourceRegister(i);
      uint32_t mappedRegister = Sim()->getDecoder()->map_register(sourceRegister);

      uint64_t producerSequenceNumber;
      LOG_ASSERT_ERROR(sourceRegister < Sim()->getDecoder()->last_reg(), "Source register src[%u]=%u is invalid", i, sourceRegister);

      if ((producerSequenceNumber = producers[sourceRegister]) != INVALID_SEQNR)
      {
         if (producerSequenceNumber >= lowestValidSequenceNumber)
         {
            for (uint64_t k = 0; k <= producerLength[sourceRegister]; k++) {
               if (producerSequenceNumber < microOp.getSequenceNumber() - microOp.getMicroOpTypeOffset()) {
                  microOp.addDependency(producerSequenceNumber + k);
                  microOp.addRegDependency(producerSequenceNumber + k);
               }
            }
         }
         else
         {
            producers[mappedRegister] = INVALID_SEQNR;
         }
      }
   }

   // producerLength:
   // (0) vluxei v24,(a0),v24 // index-0
   // (1) vluxei v24,(a0),v24 // index-1
   // v24 is associated with (0) and (1)
   // producer[v24] = (0) and producerLength[v24] = 1;
   // --> consumer should depends on producer[v24] and producer[v24]+1
   static int microop_length = 0;
   if (microOp.isFirst()) {
      microop_length = 0;
   } else {
      microop_length ++;
   }
   // if (microOp.getMicroOp()->isVector() &&
   //     !microOp.getMicroOp()->canVecSquash()) {
   //    for(uint32_t i = 0; i < microOp.getMicroOp()->getDestinationRegistersLength(); i++)
   //    {
   //       uint32_t destinationRegister = microOp.getMicroOp()->getDestinationRegister(i);
   //       LOG_ASSERT_ERROR(destinationRegister < Sim()->getDecoder()->last_reg(), "Destination register dst[%u] = %u is invalid", i, destinationRegister);
   //       if (microOp.isFirst()) {
   //          producerLength[destinationRegister] = 0;
   //       } else {
   //          producerLength[destinationRegister]++;
   //       }
   //    }
   // } else {
   //    for(uint32_t i = 0; i < microOp.getMicroOp()->getDestinationRegistersLength(); i++)
   //    {
   //       uint32_t destinationRegister = microOp.getMicroOp()->getDestinationRegister(i);
   //       LOG_ASSERT_ERROR(destinationRegister < Sim()->getDecoder()->last_reg(), "Destination register dst[%u] = %u is invalid", i, destinationRegister);
   //       producerLength[destinationRegister] = 0;
   //    }
   // }

   // // ReserveFlow: 依存関係の伝播（ベクトルレジスタのみ）
   // // ソースレジスタのooo_dependencyフラグをチェックし、デスティネーションレジスタに伝播
   // bool has_source_ooo_dependency = false;
   // for(uint32_t i = 0; i < microOp.getMicroOp()->getSourceRegistersLength(); i++)
   // {
   //    dl::Decoder::decoder_reg sourceRegister = microOp.getMicroOp()->getSourceRegister(i);
   //    if (Sim()->getDecoder()->is_reg_vector(sourceRegister) && hasOooDependency(sourceRegister)) {
   //       has_source_ooo_dependency = true;
   //       break;
   //    }
   // }

   // Intermediate Vector Instruction doent' update producer register
   // VLUXEI case
   // vluxei v24,(a0),v24
   // -->
   // (0) vluxei v24,(a0),v24 // index-0
   // (1) vluxei v24,(a0),v24 // index-1
   // Then 1 and 0 are issued in same time, it may apper dependencies v24 between (0) and (1)
   // So, in this case (0) doesn't update producer denependency
   //
   if (microOp.getMicroOp()->isVector() &&
       !microOp.getMicroOp()->canVecSquash()) {
      if (microOp.isLast()) {
         for(uint32_t i = 0; i < microOp.getMicroOp()->getDestinationRegistersLength(); i++) {
            uint32_t destinationRegister = microOp.getMicroOp()->getDestinationRegister(i);
            LOG_ASSERT_ERROR(destinationRegister < Sim()->getDecoder()->last_reg(), "Destination register dst[%u] = %u is invalid", i, destinationRegister);
            producers[destinationRegister] = microOp.getSequenceNumber() - microop_length;
            producerLength[destinationRegister] = microop_length;
            
            // // ReserveFlow: ソースレジスタにooo_dependencyフラグがある場合、デスティネーションレジスタ（ベクトルレジスタのみ）に伝播
            // if (has_source_ooo_dependency && Sim()->getDecoder()->is_reg_vector(destinationRegister)) {
            //    setOooDependency(destinationRegister);
            // }
         }  
      } else {
         // Not UnitStride, Gather/Scatter instructions are Issued in same time, then prevent Intermeditae Update
         return;
      }
   } else {
      // Update the producers
      for(uint32_t i = 0; i < microOp.getMicroOp()->getDestinationRegistersLength(); i++)
      {
         uint32_t destinationRegister = microOp.getMicroOp()->getDestinationRegister(i);
         LOG_ASSERT_ERROR(destinationRegister < Sim()->getDecoder()->last_reg(), "Destination register dst[%u] = %u is invalid", i, destinationRegister);
         producers[destinationRegister] = microOp.getSequenceNumber() - microop_length;
         producerLength[destinationRegister] = microop_length;
         
         // // ReserveFlow: ソースレジスタにooo_dependencyフラグがある場合、デスティネーションレジスタ（ベクトルレジスタのみ）に伝播
         // if (has_source_ooo_dependency && Sim()->getDecoder()->is_reg_vector(destinationRegister)) {
         //    setOooDependency(destinationRegister);
         // }
      }
   }
}

uint64_t RegisterDependencies::peekProducer(dl::Decoder::decoder_reg reg, uint64_t lowestValidSequenceNumber)
{
   if (reg == dl::Decoder::DL_REG_INVALID)
      return INVALID_SEQNR;

   uint64_t producerSequenceNumber = producers[reg];
   if (producerSequenceNumber == INVALID_SEQNR || producerSequenceNumber < lowestValidSequenceNumber)
      return INVALID_SEQNR;

   return producerSequenceNumber;
}

void RegisterDependencies::clear()
{
   for(uint32_t i = 0; i < Sim()->getDecoder()->last_reg(); i++)
   {
      producers[i] = INVALID_SEQNR;
      producerLength[i] = 0;
      ooo_dependency[i] = false;
      consumed[i] = false;
      stat_set_epoch[i] = 0;
   }
   m_flag_activity = false;
   m_idle_age = 0;
   m_stat_epoch = 0;
}

void RegisterDependencies::setOooDependency(dl::Decoder::decoder_reg reg)
{
   if (reg == dl::Decoder::DL_REG_INVALID)
      return;
   
   uint32_t mappedRegister = Sim()->getDecoder()->map_register(reg);
   ooo_dependency[mappedRegister] = true;
   consumed[mappedRegister] = false;  // 新規set時は未消費
   m_flag_activity = true;            // idle全クリア用: flag状態が動いた
   stat_set_epoch[mappedRegister] = m_stat_epoch;  // 計装: 生存期間算出用
}

bool RegisterDependencies::hasOooDependency(dl::Decoder::decoder_reg reg)
{
   if (reg == dl::Decoder::DL_REG_INVALID)
      return false;
   
   uint32_t mappedRegister = Sim()->getDecoder()->map_register(reg);
   return ooo_dependency[mappedRegister];
}

void RegisterDependencies::clearOooDependency(dl::Decoder::decoder_reg reg)
{
   if (reg == dl::Decoder::DL_REG_INVALID)
      return;
   
   uint32_t mappedRegister = Sim()->getDecoder()->map_register(reg);
   ooo_dependency[mappedRegister] = false;
}

void RegisterDependencies::clearAllOooDependency()
{
   // すべてのレジスタをループし、ベクトルレジスタの場合はooo_dependencyフラグをクリア
   for(uint32_t i = 0; i < Sim()->getDecoder()->last_reg(); i++)
   {
      dl::Decoder::decoder_reg reg = static_cast<dl::Decoder::decoder_reg>(i);
      if (Sim()->getDecoder()->is_reg_vector(reg)) {
         ooo_dependency[i] = false;
      }
   }
}

// consume-based clear プロトタイプ (2026-06-17)
// consumerがflag付きレジスタを読んだら消費ビットを立てる（即クリアはしない＝多重consumer対応）
void RegisterDependencies::markOooConsumed(dl::Decoder::decoder_reg reg)
{
   if (reg == dl::Decoder::DL_REG_INVALID)
      return;

   uint32_t mappedRegister = Sim()->getDecoder()->map_register(reg);
   if (ooo_dependency[mappedRegister]) {
      if (!consumed[mappedRegister]) stat_consume_marks++;  // 計装: false→true の回数
      consumed[mappedRegister] = true;
      m_flag_activity = true;  // idle全クリア用: flagが消費された
   }
}

// 分岐到達時:
//  (1) 消費済みのベクトルレジスタの ooo_dependency をまとめてクリア（未消費=producer→consumer
//      途中の flag は保持して分岐を跨がせる）。HWでは ooo_dependency &= ~consumed の1サイクル。
//  (2) idle全クリア安全網: 前回分岐以降に flag の set/consume が無ければ idle_age を進め、
//      idle_threshold 超で「その領域を抜けた」とみなし全クリア（消費されず死んだ flag/脱出残骸を回収）。
//      activity があれば idle_age を 0 にリセット。HWはカウンタ1本+比較器1個。
void RegisterDependencies::commitOooClearOnBranch(uint32_t idle_threshold)
{
   // (1) 消費済みクリア（＋計装: 生存フラグ数・生存期間・解放本数）
   uint32_t live = 0, freed_partial = 0;
   for(uint32_t i = 0; i < Sim()->getDecoder()->last_reg(); i++)
   {
      dl::Decoder::decoder_reg reg = static_cast<dl::Decoder::decoder_reg>(i);
      if (!Sim()->getDecoder()->is_reg_vector(reg))
         continue;
      if (!ooo_dependency[i])
         continue;
      live++;
      if (consumed[i]) {
         uint64_t lt = m_stat_epoch - stat_set_epoch[i];  // 生存期間(分岐数)
         stat_life_sum += lt; if (lt > stat_life_max) stat_life_max = lt; stat_life_count++;
         ooo_dependency[i] = false;
         consumed[i] = false;
         freed_partial++;
      }
   }
   stat_live_sum += live; if (live > stat_live_max) stat_live_max = live;
   if (freed_partial) { stat_branch_pclear++; stat_clear_events++; stat_regs_freed += freed_partial; }

   // (2) idle全クリア安全網（＋計装）
   if (m_flag_activity) {
      m_idle_age = 0;
   } else if (++m_idle_age >= idle_threshold) {
      uint32_t freed_idle = 0;
      for(uint32_t i = 0; i < Sim()->getDecoder()->last_reg(); i++) {
         dl::Decoder::decoder_reg reg = static_cast<dl::Decoder::decoder_reg>(i);
         if (Sim()->getDecoder()->is_reg_vector(reg) && ooo_dependency[i]) {
            uint64_t lt = m_stat_epoch - stat_set_epoch[i];
            stat_life_sum += lt; if (lt > stat_life_max) stat_life_max = lt; stat_life_count++;
            ooo_dependency[i] = false;
            consumed[i] = false;
            freed_idle++;
         }
      }
      if (freed_idle) { stat_idle_clear++; stat_clear_events++; stat_regs_freed += freed_idle; }
      m_idle_age = 0;
   }
   m_flag_activity = false;
   stat_branches++;
   m_stat_epoch++;
}
