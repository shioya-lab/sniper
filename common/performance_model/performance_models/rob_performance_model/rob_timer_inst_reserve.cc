#include "rob_contention.h"
#include "rob_timer.h"
#include <algorithm>
#include <cstdio>
#include <iterator>

void RobTimer::manageInstructionReserve (RobEntry *entry)
{
  LOG_ASSERT_ERROR(!entry->uop->isReserveInst() &&
                       !entry->uop->isStrongPriorityInst(),
                   "Priority must not allocate before execution");
  if (m_vec_reserve_policy == VecReserveParOOO) {
    manageInstructionParOOO2(entry);
    updateParOOO2VecWriteFIFO(entry);
  } else if (m_vec_reserve_policy == VecReserveStatic) {
    manageInstructionStatic (entry);
  } else if (m_vec_reserve_policy == VecReserveNWindow) {
    // ベクトルロードのみをリオーダリング対象とする簡潔な方法
    manageInstructionNWindow(entry);
  } else if (m_vec_reserve_policy == VecReserveAlways) {
    // 常にベクトル命令を予約に回す方針
    manageInstructionReserveVecAll(entry);
  } else if (m_vec_reserve_policy == VecReserveFlow) {
    // ReserveFlow: レジスタフロー解析による動的なInO/OoO判定
    manageInstructionRegisterFlowAnalysis(entry);
  }
}

//
// 自分のエントリが優先命令さ削除対象キューに入っていれば、削除する
//
void RobTimer::RemovePriorityQueue (RobEntry *entry)
{
  UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();

  auto priority_remove_queue_it = m_priority_manager->getPriorityRemoveQueue();
  auto remove_it = std::find(
      priority_remove_queue_it->begin(), priority_remove_queue_it->end(),
      entry_pc);
  if (remove_it == priority_remove_queue_it->end()) {
    return;
  }
  m_priority_manager->removePriority(entry_pc);
  priority_remove_queue_it->erase(remove_it);
  // RESERVE_DEBUG_PRINTF ("size of priority_remove_queue: %ld\n", priority_remove_queue_it->size());
  RESERVE_DEBUG_PRINTF ("%ld: Priority remove propagation phase: from PC=%08lx\n",
                   now.getCycleCount(),
                   entry_pc);

  // Backpropagate the removing of the priority of the instruction
  for (size_t idx = 0; idx < entry->uop->getDependenciesLength(); ++idx) {
    RobEntry *waiting_entry =
        this->findEntryBySequenceNumber(entry->uop->getDependency(idx));

    bool is_waiting_entry_vector_dest_reg =
        waiting_entry->uop->getMicroOp()->getDestinationRegistersLength() &&
        Sim()->getDecoder()->is_reg_vector(
            waiting_entry->uop->getMicroOp()->getDestinationRegister(0));
    if (is_waiting_entry_vector_dest_reg) {
      UInt64 wait_entry_pc =
          waiting_entry->uop->getMicroOp()->getInstruction()->getAddress();
      auto same_it = std::find(
        priority_remove_queue_it->begin(), priority_remove_queue_it->end(),
        wait_entry_pc);
      if (m_priority_manager->getPriority(wait_entry_pc) != PriorityManager::inst_priority_t::High) {
        continue;
      }
      if (same_it == priority_remove_queue_it->end()) {
        priority_remove_queue_it->push_back(wait_entry_pc);
        RESERVE_DEBUG_PRINTF("%ld: idx=%ld, Priority Remove Candidate: PC=%08lx\n",
                        now.getCycleCount(), idx, wait_entry_pc);
      }
    }
  }
}

// ReserveFlow: レジスタフロー解析による動的なInO/OoO判定
void RobTimer::manageInstructionRegisterFlowAnalysis(RobEntry *entry)
{
  if (entry->uop->getMicroOp()->isBranch()) {
    if (entry->uop->isLast()) {
      // consume-based clear プロトタイプ (2026-06-17):
      //   旧実装は「若いPC backedge で clearAllOooDependency() 全消去」だったため、
      //   bfs(TDStep) のように gather→consumer が backedge を跨ぐと、立てた ooo_dependency が
      //   consumer に読まれる前に消えて不発になった。
      //   新実装は全消去をやめ、前回分岐以降に consumer に「消費された」ベクトルレジスタの
      //   ooo_dependency だけをこの分岐でまとめてクリアする（未消費=producer→consumer 途中の
      //   flag は分岐を跨いで保持）。分岐方向(若い/古い)には依存しないため前方分岐の追跡/検出は不要。
      //   set/consume が idle_threshold 分岐ぶん途絶えたら領域脱出とみなし全クリアで残骸回収。
      registerDependencies->commitOooClearOnBranch(4 /* idle_threshold: flag非活動が続いたら全クリアする分岐数 */);

      for (auto &trigger_entry : m_regflow_ino_trigger_table) {
        trigger_entry.hit_history = false;
      }
    }
    return;
  }

  // キャッシュミス検出時にPCをテーブルに追加（dispatch付近）
  if (entry->uop->getMicroOp()->isVecLoad() && entry->uop->isLast()) {
    UInt64 pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
    SInt8 counter = m_mem_stats->getSaturationCounter(pc);
    // Saturation Counterが閾値以上の場合はキャッシュミスと判定
    if (counter >= m_MISS_RATE_THRESHOLD) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: High miss-rate detected at PC=%08lx(SeqID=%ld) (counter=%d, threshold=%d)\n",
              now.getCycleCount(), pc, entry->uop->getSequenceNumber(), counter, m_MISS_RATE_THRESHOLD);

      // 再ミス化時の復帰 (2026-07-07): 既にテーブルにあり ignore 抑制中の load が
      // 再び高ミスに転じたら ignore=false に戻して発火を復帰させる(下の add は
      // none_of で弾かれ再追加されないため、ここで明示的に復帰させる必要がある)。
      {
        auto react_it = std::find_if(
            m_regflow_ino_trigger_table.begin(),
            m_regflow_ino_trigger_table.end(),
            [pc](const regflow_trigger_entry_t &e) { return e.pc == pc; });
        if (react_it != m_regflow_ino_trigger_table.end() && react_it->ignore) {
          react_it->ignore = false;
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Re-activating PC=%08lx(SeqID=%ld) (ignore=false, counter=%d >= threshold again)\n",
                  now.getCycleCount(), pc, entry->uop->getSequenceNumber(), counter);
        }
      }

      // ハザード無効化 (item C, 2026-07-07, 粗い版): この load が MISS(OoO)化したとき、
      // 同区間で先に実行済み(hit_history)かつ inorder_ok のエントリを ignore で無効化する。
      // それらは この miss より前に実行された=上流にいる可能性があり、下流ミス(この load)を
      // 養う恐れがあるため、in-order 化を止める。粗い(実 feeder でない独立チェーンも巻き込む=安全側)。
      for (auto &e : m_regflow_ino_trigger_table) {
        if (e.hit_history && e.inorder_ok && !e.ignore) {
          e.ignore = true;
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Hazard: disabling inorder_ok PC=%08lx (before miss PC=%08lx)\n",
                  now.getCycleCount(), e.pc, pc);
        }
      }
      // 自身が miss 化したので inorder_ok を落とす
      {
        auto self_it = std::find_if(m_regflow_ino_trigger_table.begin(), m_regflow_ino_trigger_table.end(),
            [pc](const regflow_trigger_entry_t &e){ return e.pc == pc; });
        if (self_it != m_regflow_ino_trigger_table.end()) self_it->inorder_ok = false;
      }

      // 祖先トリガの存在判定: ooo_dependency を参照する高負荷ロードなら、近傍の既存トリガに無視フラグ
      bool depends_on_trigger = false;
      for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); i++) {
        dl::Decoder::decoder_reg source_reg = entry->uop->getMicroOp()->getSourceRegister(i);
        if (Sim()->getDecoder()->is_reg_vector(source_reg) &&
            registerDependencies->hasOooDependency(source_reg)) {
          depends_on_trigger = true;
          break;
        }
      }
      if (depends_on_trigger) {
        auto found_it = std::find_if(
            m_regflow_ino_trigger_table.begin(),
            m_regflow_ino_trigger_table.end(),
            [pc](const regflow_trigger_entry_t &entry) { return entry.pc == pc; });
        if (found_it != m_regflow_ino_trigger_table.end()) {
          for (auto it = m_regflow_ino_trigger_table.begin(); it != found_it; ++it) {
            if (it->hit_history) {
              it->ignore = true;
              RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Setting ignore flag for PC=%08lx by PC=%08lx\n",
                      now.getCycleCount(), it->pc, pc);
            }
          }
        }
      }
    }
    // カウンタ低下時: hit 優勢化した load 自身を in-order 実行候補に (item C, 2026-07-07)。
    // 確実にヒットする load は短レイテンシで OoO 資源が不要なので inorder_ok=true。miss ロール
    // (ooo_dependency 発火)は発火側の !inorder_ok ゲートで自動的に止まる(旧 sticky-suppress の
    // ignore=true 置換)。ハザード(下流 miss を養う)時は counter>=threshold 側で ignore 化される。
    // ヒステリシス(inorder_ok 化 <= -threshold / miss ロール復帰 >= +threshold)。
    else if (counter <= -m_MISS_RATE_THRESHOLD) {
      auto hit_it = std::find_if(
          m_regflow_ino_trigger_table.begin(),
          m_regflow_ino_trigger_table.end(),
          [pc](const regflow_trigger_entry_t &e) { return e.pc == pc; });
      if (hit_it != m_regflow_ino_trigger_table.end()) {
        if (!hit_it->inorder_ok) {
          hit_it->inorder_ok = true;
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: PC=%08lx(SeqID=%ld) marked inorder_ok (counter=%d <= -threshold, hit-dominant)\n",
                  now.getCycleCount(), pc, entry->uop->getSequenceNumber(), counter);
        }
      } else {
        // 未登録の hit 優勢 load を inorder_ok=true で新規登録 (item C 改, 2026-07-07)。
        // これが無いと「一度もミスせずテーブルに入らない純ヒット load」が永遠に in-order 化されない
        // (テーブル登録は従来 counter>=threshold=MISS でしか起きなかった)。全ヒット→全 in-order を実現する。
        if (m_regflow_ino_trigger_table.size() >= 8) {
          UInt64 removed_pc = m_regflow_ino_trigger_table.front().pc;
          m_regflow_ino_trigger_table.pop_front();
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Table full, removing oldest PC=%08lx(SeqID=%ld) (for inorder_ok add)\n",
                  now.getCycleCount(), removed_pc, entry->uop->getSequenceNumber());
        }
        m_regflow_ino_trigger_table.push_back({pc, false, false, true});  // inorder_ok=true で登録
        RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Added PC=%08lx(SeqID=%ld) to table as inorder_ok (hit-dominant, never-missed, counter=%d)\n",
                now.getCycleCount(), pc, entry->uop->getSequenceNumber(), counter);
      }
    }

    if (counter >= m_MISS_RATE_THRESHOLD &&
        std::none_of(m_regflow_ino_trigger_table.begin(),
                     m_regflow_ino_trigger_table.end(),
                     [pc](const regflow_trigger_entry_t &entry) { return entry.pc == pc; })) {
      // PCをテーブルに追加（OoO実行の条件開始のトリガとして、無視フラグはfalse）
      if (m_regflow_ino_trigger_table.size() >= 8) {
        // テーブルが満杯の場合、古いPCを削除（FIFOで先頭を削除）
        UInt64 removed_pc = m_regflow_ino_trigger_table.front().pc;
        m_regflow_ino_trigger_table.pop_front();
        RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Table full, removing oldest PC=%08lx(SeqID=%ld) (table size before removal: %zu)\n",
                now.getCycleCount(), removed_pc, entry->uop->getSequenceNumber(), m_regflow_ino_trigger_table.size() + 1);
      }
      m_regflow_ino_trigger_table.push_back({pc, false, false, false});  // 新規追加時は無視フラグ/履歴/inorder_okはfalse
      RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Added PC=%08lx(SeqID=%ld) to table (table size: %zu)\n",
              now.getCycleCount(), pc, entry->uop->getSequenceNumber(), m_regflow_ino_trigger_table.size());
      for (auto it = m_regflow_ino_trigger_table.begin(); it != m_regflow_ino_trigger_table.end(); ++it) {
        RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Table: PC=%08lx(IgnoreFlag=%d, History=%d)\n",
                now.getCycleCount(), it->pc, it->ignore, it->hit_history);
      }
    }
  }

  // ReserveFlow: テーブルに含まれるPCの命令が発見された場合、レジスタフラグを設定（OoO実行の条件開始）
  UInt64 pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
  // テーブルに含まれ、かつ無視フラグが立っていない場合のみ、レジスタフラグを設定
  auto it = std::find_if(
      m_regflow_ino_trigger_table.begin(),
      m_regflow_ino_trigger_table.end(),
      [pc](const regflow_trigger_entry_t &entry) { return entry.pc == pc; });
  if (it != m_regflow_ino_trigger_table.end() &&
      !it->ignore &&  // 無視フラグが立っていない（false）場合のみ
      entry->uop->getMicroOp()->getDestinationRegistersLength() > 0) {

   if (it->inorder_ok) {
      // hit 優勢 load 自身を in-order 実行 (item C)。消費側は Reserve 化しない
      // (この load の dest ooo_dependency は下の dataflow 再計算で clear され、consumer は OoO のまま)。
      // ★多uop load 対策: 物理レジスタ確保は first uop で決まり(register_manager AllocateRegister)、
      //   非first は dispatch 時に first から reserve を継承(rob_timer.cc:1543/1585, 伝搬のみ)。
      //   uop ごとに setReserveInst すると、飽和カウンタが uop 間で跨いで変化した時に
      //   first=normal(確保)/last=reserve(解放スキップ)となりレジスタ会計が +1 リークする。
      //   よって setReserveInst は first uop のみに限定し、残りは inheritance に委ねる。
      if (entry->uop->isFirst()) {
         entry->uop->setReserveInst();
         RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: PC=%08lx(SeqID=%ld) self in-order (inorder_ok load)\n",
                 now.getCycleCount(), pc, entry->uop->getSequenceNumber());
      }
      it->hit_history = true;  // 実行済み印(ハザード順序判定に使用)
      // return せず下の dataflow へ fall-through(dest flag クリアのため)
   } else {

    bool has_ooo_dependency = false;
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); i++) {
      dl::Decoder::decoder_reg source_reg = entry->uop->getMicroOp()->getSourceRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(source_reg) &&
          registerDependencies->hasOooDependency(source_reg)) {
        has_ooo_dependency = true;
      }
    }

    if (has_ooo_dependency) {
      for (auto older = m_regflow_ino_trigger_table.begin(); older != m_regflow_ino_trigger_table.end(); ++older) {
        if (older == it) {
          continue;
        }
        if (older->hit_history) {
          older->ignore = true;
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Setting ignore flag for PC=%08lx(SeqID=%ld) (older entry)\n",
                  now.getCycleCount(), older->pc, entry->uop->getSequenceNumber());
        }
      }
    }

    it->hit_history = true;
    RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Setting ooo_dependency flag for PC=%08lx(SeqID=%ld) (trigger instruction)\n",
            now.getCycleCount(), pc, entry->uop->getSequenceNumber());

    // デスティネーションレジスタ（ベクトルレジスタのみ）にフラグを設定
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getDestinationRegistersLength(); i++) {
      dl::Decoder::decoder_reg dest_reg = entry->uop->getMicroOp()->getDestinationRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(dest_reg)) {
        registerDependencies->setOooDependency(dest_reg);
        RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow:   Set ooo_dependency for vector register v%02u\n",
                now.getCycleCount(), dest_reg - 64);
        if (entry->uop->isLast()) {
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow:    ooo_dependency: ", now.getCycleCount());
          for (int j = 64; j < 96; j++) {
            RESERVE_DEBUG_PRINTF("v%02u: %d ", j - 64, registerDependencies->hasOooDependency(j));
            if ((j - 64) % 8 == 7) {
              RESERVE_DEBUG_PRINTF("\n                              ");
            }
          }
          RESERVE_DEBUG_PRINTF("\n");
        }
      }
    }
    return;
   }  // end else: miss-trigger ロール(!inorder_ok)
  } else if (it != m_regflow_ino_trigger_table.end() && it->ignore) {
    // ignore された(抑制された)trigger は trigger 扱いしない。
    // ★return せず下のデータフロー再計算へ fall-through する。
    //   こうしないと ignore 命令(例: index ロード vle)が dest フラグを再計算できず、
    //   前の trigger が残した flag が使い回しレジスタ(v11)に残留し、後続(vsll)を誤って in-order 化する。
    RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: PC=%08lx(SeqID=%ld) is in table but ignored (fall-through to dataflow recompute)\n",
            now.getCycleCount(), pc, entry->uop->getSequenceNumber());
  }

  // データフロー伝搬 (2026-06-18): ここに来るのは非trigger命令。dest.flag をソースから再計算する。
  //   ・src に flag 付きあり  → in-order(Reserve) かつ dest に flag を伝搬(set)
  //   ・src に flag 付きなし  → 独立な再定義＝値ライフタイム終了 → dest の flag をクリア
  //   ・dest 無し命令(store/分岐/scalar reduction 等)は触らない＝他レジスタの flag は不変
  //   多uop は isLast の dest でのみ再計算(中間uopでは触らない＝旧スコアボードの罠回避)。
  bool any_src_flagged = false;
  UInt64 pc_check = entry->uop->getMicroOp()->getInstruction()->getAddress();
  for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); i++) {
    dl::Decoder::decoder_reg source_reg = entry->uop->getMicroOp()->getSourceRegister(i);
    if (Sim()->getDecoder()->is_reg_vector(source_reg) && registerDependencies->hasOooDependency(source_reg)) {
      any_src_flagged = true;
      break;
    }
  }

  if (any_src_flagged) {
    entry->uop->setReserveInst();  // in-order 実行を強制
  }

  if (entry->uop->isLast()) {
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getDestinationRegistersLength(); i++) {
      dl::Decoder::decoder_reg dest_reg = entry->uop->getMicroOp()->getDestinationRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(dest_reg)) {
        if (any_src_flagged)
          registerDependencies->setOooDependency(dest_reg);    // 伝搬(set)
        else
          registerDependencies->clearOooDependency(dest_reg);  // 独立再定義 → クリア
      }
    }
    if (any_src_flagged) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: PC=%08lx(SeqID=%ld) set to Reserve (in-order execution)\n",
              now.getCycleCount(), pc_check, entry->uop->getSequenceNumber());
    }
  }
}

// VecReserveParOOO2: キャッシュヒット率に基づくフロー解析
// - 高ミス率な命令をトリガにして優先度をHighに設定
// - 逆依存テーブルにより依存元の命令のPCを登録し、高優先度を伝搬
// - Trigger以降はレジスタフラグを立て、Reserveな命令を伝搬
void RobTimer::manageInstructionParOOO2(RobEntry *entry)
{
  if (entry->uop->getMicroOp()->isBranch()) {
    if (entry->uop->isLast()) {
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Branch executed %08lx: Clear all ooo_dependency flags for vector registers\n",
      //         now.getCycleCount(), entry->uop->getMicroOp()->getInstruction()->getAddress());

      // Forward branch tracking (same as NWindow)
      UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
      m_pending_branch_check = true;
      m_pending_branch_pc = entry_pc;
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Branch detected %08lx, waiting for next instruction\n",
      //         now.getCycleCount(), entry_pc);

      bool is_backward_branch =
          (m_backward_branch_table.find(entry_pc) != m_backward_branch_table.end());
      if (is_backward_branch) {
        registerDependencies->clearAllOooDependency();
        m_parooo2_vec_write_fifo.clear();
        RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Forward branch executed %08lx. Clear the vec_write_fifo\n",
                now.getCycleCount(), entry_pc);
      } else {
        // RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Branch %08lx not confirmed as forward branch yet\n",
        //         now.getCycleCount(), entry_pc);
      }
    }
    return;
  }

  // Forward branch detection on next instruction (same as NWindow)
  if (entry->uop->isFirst() && m_pending_branch_check) {
    UInt64 branch_pc = m_pending_branch_pc;
    UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
    if (entry_pc < branch_pc) {
      m_backward_branch_table.insert(branch_pc);
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Confirmed forward branch %08lx -> %08lx\n",
      //         now.getCycleCount(), branch_pc, entry_pc);
    } else {
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Confirmed backward branch %08lx -> %08lx\n",
      //         now.getCycleCount(), branch_pc, entry_pc);
    }
    m_pending_branch_check = false;
  }

  UInt64 pc = entry->uop->getMicroOp()->getInstruction()->getAddress();

  // キャッシュミス率が高いベクトルロード命令をトリガとして登録
  if (entry->uop->getMicroOp()->isVecLoad() && entry->uop->isLast()) {
    SInt8 counter = m_mem_stats->getSaturationCounter(pc);
    if (counter >= m_MISS_RATE_THRESHOLD &&
        std::find(m_parooo2_trigger_table.begin(), m_parooo2_trigger_table.end(), pc) ==
            m_parooo2_trigger_table.end()) {
      if (m_parooo2_trigger_table.size() >= m_PAROOO2_TRIGGER_TABLE_SIZE) {
        UInt64 removed_pc = m_parooo2_trigger_table.front();
        m_parooo2_trigger_table.pop_front();
        RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Trigger table full, removing PC=%08lx\n",
                now.getCycleCount(), removed_pc);
      }
      m_parooo2_trigger_table.push_back(pc);
      RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: High miss-rate detected at PC=%08lx(SeqID=%ld) (counter=%d, threshold=%d)\n",
              now.getCycleCount(), pc, entry->uop->getSequenceNumber(), counter, -m_MISS_RATE_THRESHOLD);
    }
  }

  bool is_trigger =
      std::find(m_parooo2_trigger_table.begin(), m_parooo2_trigger_table.end(), pc) !=
      m_parooo2_trigger_table.end();
  bool is_backward =
      std::find(m_parooo2_backward_dep_table.begin(), m_parooo2_backward_dep_table.end(), pc) !=
      m_parooo2_backward_dep_table.end();

  // 逆依存テーブルに入っている命令はトリガとして扱わず無視する
  bool do_register_backward = false;
  if (is_backward) {
    do_register_backward = true;
    // backward_dep_table に含まれる命令は trigger_table から無効化
    m_parooo2_trigger_table.erase(
        std::remove_if(m_parooo2_trigger_table.begin(),
                       m_parooo2_trigger_table.end(),
                       [this](UInt64 trigger_pc) {
                         return std::find(m_parooo2_backward_dep_table.begin(),
                                          m_parooo2_backward_dep_table.end(),
                                          trigger_pc) != m_parooo2_backward_dep_table.end();
                       }),
        m_parooo2_trigger_table.end());
    if (is_trigger) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Ignore trigger PC=%08lx(SeqID=%ld) (backward entry)\n",
              now.getCycleCount(), pc, entry->uop->getSequenceNumber());
      is_trigger = false;
    }
  }

  // トリガ命令は高優先度化し、逆依存を登録
  if (is_trigger) {
    do_register_backward = true;
    m_priority_manager->setPriority(pc, PriorityManager::inst_priority_t::High);
    m_priority_manager->AddHighInst(pc);
    entry->uop->setStrongPriorityInst();
    RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Set High priority PC=%08lx(SeqID=%ld) (trigger=%d, backward=%d)\n",
            now.getCycleCount(), pc, entry->uop->getSequenceNumber(), is_trigger, is_backward);

    // デスティネーションレジスタ（ベクトルレジスタのみ）にフラグを設定
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getDestinationRegistersLength(); i++) {
      dl::Decoder::decoder_reg dest_reg = entry->uop->getMicroOp()->getDestinationRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(dest_reg)) {
        registerDependencies->setOooDependency(dest_reg);
      }
    }

  }

  // 逆依存テーブルへ依存元の命令を登録（トリガ/逆依存のどちらでも登録）
  if (do_register_backward) {
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); ++i) {
      dl::Decoder::decoder_reg src_reg = entry->uop->getMicroOp()->getSourceRegister(i);
      if (!Sim()->getDecoder()->is_reg_vector(src_reg)) {
        continue;
      }
      for (auto it = m_parooo2_vec_write_fifo.rbegin();
          it != m_parooo2_vec_write_fifo.rend();
          ++it) {
          // vec_write_fifoの中身をとりあえずダンプしながらループする
          RESERVE_DEBUG_PRINTF ("%ld:   VecWriteFIFO Entry: PC=%08lx, dest_regs=v%d\n",
                               now.getCycleCount(), it->pc, it->dest_regs[0] - 64);
          if (std::find(it->dest_regs.begin(), it->dest_regs.end(), src_reg) ==
            it->dest_regs.end()) {
            continue;
          }
         UInt64 dep_pc = it->pc;
         if (std::find(m_parooo2_backward_dep_table.begin(),
                       m_parooo2_backward_dep_table.end(),
                       dep_pc) == m_parooo2_backward_dep_table.end()) {
            if (m_parooo2_backward_dep_table.size() >= m_BACKWORD_DEP_TABLE_SIZE) {
               m_parooo2_backward_dep_table.pop_front();
            }
            m_parooo2_backward_dep_table.push_back(dep_pc);
            RESERVE_DEBUG_PRINTF("%ld: VecReserveParOOO2: Backward dep registered PC=%08lx (from PC=%08lx)\n",
                                 now.getCycleCount(), dep_pc, pc);
         }
         break;
      }
    }
    if (is_trigger) {
      return;
    }
  }

  // Reserveな命令の伝搬: ソースレジスタにフラグがある場合はインオーダ実行
  bool should_inorder = false;
  for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); i++) {
    dl::Decoder::decoder_reg source_reg = entry->uop->getMicroOp()->getSourceRegister(i);
    if (Sim()->getDecoder()->is_reg_vector(source_reg) &&
        registerDependencies->hasOooDependency(source_reg)) {
      should_inorder = true;
      for (uint32_t j = 0; j < entry->uop->getMicroOp()->getDestinationRegistersLength(); j++) {
        dl::Decoder::decoder_reg dest_reg = entry->uop->getMicroOp()->getDestinationRegister(j);
        if (Sim()->getDecoder()->is_reg_vector(dest_reg)) {
          registerDependencies->setOooDependency(dest_reg);
        }
      }
      break;
    }
  }

  if (should_inorder) {
    entry->uop->setReserveInst();
  }
}

void RobTimer::updateParOOO2VecWriteFIFO(RobEntry *entry)
{
  UInt64 pc = entry->uop->getMicroOp()->getInstruction()->getAddress();

  // 命令が完了したらVecWriteFIFOに登録
  if (entry->uop->isLast()) {
    std::vector<dl::Decoder::decoder_reg> dest_regs;
    for (uint32_t i = 0;
        i < entry->uop->getMicroOp()->getDestinationRegistersLength(); ++i) {
      dl::Decoder::decoder_reg dest_reg =
          entry->uop->getMicroOp()->getDestinationRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(dest_reg)) {
        dest_regs.push_back(dest_reg);
      }
    }
    if (!dest_regs.empty()) {
      if (m_parooo2_vec_write_fifo.size() >= m_PAROOO2_VEC_WRITE_FIFO_SIZE) {
        m_parooo2_vec_write_fifo.pop_front();
      }
      m_parooo2_vec_write_fifo.push_back({pc, std::move(dest_regs)});
      RESERVE_DEBUG_PRINTF(
          "%ld: VecReserveParOOO2: Added to VecWriteFIFO PC=%08lx\n",
          now.getCycleCount(), pc);
      for (auto it = m_parooo2_vec_write_fifo.begin();
          it != m_parooo2_vec_write_fifo.end(); ++it) {
        RESERVE_DEBUG_PRINTF("%ld:   VecWriteFIFO Entry: PC=%08lx\n",
                            now.getCycleCount(), it->pc);
      }
    }
  }
}


/*
 * 優先度の伝搬:
 * 自分が即時割り当ての命令であれば、自分が依存している命令も即時割り当ての命令でなければならない
 */
void RobTimer::PropagateHighPriorityBackward (const MicroOp* uop)
{
  // size_t reg_idx = 0;
  // for (auto it = m_vect_dest_reg_table.rbegin(); it != m_vect_dest_reg_table.rend(); ++it, ++reg_idx) {
  //   RESERVE_DEBUG_PRINTF ("m_vect_dest_reg_table[%ld]: PC=%08lx, dest_reg=%d\n",
  //     reg_idx, it->pc, it->dest_reg);
  // }
  auto uop_pc = uop->getInstruction()->getAddress();
  // ソース・オペランドを生成する命令をm_vec_histから探索して、優先度をHighにする。
  for (size_t idx = 0; idx < uop->getSourceRegistersLength(); ++idx) {
    dl::Decoder::decoder_reg src_reg = uop->getSourceRegister(idx);
    // RESERVE_DEBUG_PRINTF (" src_reg[%ld] = %d\n", idx, src_reg);
    if (Sim()->getDecoder()->is_reg_vector(src_reg)) {
      for (auto it = m_vect_dest_reg_table.rbegin(); it != m_vect_dest_reg_table.rend(); ++it) {
        if (it->pc != uop_pc && it->dest_reg == src_reg) {
          UInt64 wait_entry_pc = it->pc;
          if (m_priority_manager->getPriority(wait_entry_pc) == PriorityManager::inst_priority_t::High) {
            break;
          }
          // for (auto jt = m_backward_dep_table.begin(); jt != m_backward_dep_table.end(); ++jt) {
          //   RESERVE_DEBUG_PRINTF ("m_backward_dep_table[%ld]: PC=%08lx\n", std::distance(jt, m_backward_dep_table.begin()), *jt);
          // }
          if (std::find(m_backward_dep_table.begin(), m_backward_dep_table.end(), wait_entry_pc) == m_backward_dep_table.end()) {
            if (m_backward_dep_table.size() >= m_BACKWORD_DEP_TABLE_SIZE) {
              m_backward_dep_table.pop_front();
            }
            m_backward_dep_table.push_back(wait_entry_pc);
            RESERVE_DEBUG_PRINTF("%ld: %s idx=%ld(%s), Priority High Candidate: PC=%08lx\n",
                            now.getCycleCount(), uop->getInstruction()->getDisassembly().c_str(), idx, Sim()->getDecoder()->reg_name(src_reg), wait_entry_pc);
            break;
          }
          break;
        }
      }
    }
  }

  // UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
  // // 優先度の伝搬:
  // // 自分が即時割り当ての命令であれば、自分が依存している命令も即時割り当ての命令でなければならない
  // for (size_t idx = 0; idx < entry->uop->getDependenciesLength(); ++idx) {
  //   RobEntry *waiting_entry =
  //       this->findEntryBySequenceNumber(entry->uop->getDependency(idx));

  //   bool is_waiting_entry_vector_dest_reg =
  //       waiting_entry->uop->getMicroOp()->getDestinationRegistersLength() &&
  //       Sim()->getDecoder()->is_reg_vector(
  //           waiting_entry->uop->getMicroOp()->getDestinationRegister(0));
  //   if (is_waiting_entry_vector_dest_reg) {
  //     UInt64 wait_entry_pc =
  //         waiting_entry->uop->getMicroOp()->getInstruction()->getAddress();
  //     if (m_priority_manager->getPriority(wait_entry_pc) != PriorityManager::inst_priority_t::High) {
  //       m_priority_manager->setPriority(
  //           wait_entry_pc, PriorityManager::inst_priority_t::High);

  //       fprintf(stderr,
  //           "%ld: Priority backpropagation: Strong propagated from "
  //           "PC=%08lx to PC=%08lx\n",
  //           now.getCycleCount(),
  //           entry_pc,
  //           waiting_entry->uop->getMicroOp()->getInstruction()->getAddress());
  //     }
  //   }
  // }
}


/*
 * 優先度情報を順方向に伝搬させる
 * 低優先度の命令に依存している or 高優先度の命令に依存している
 * --> 自分も低優先度の命令になる
 */
void RobTimer::PropagatePriorityFromForward (RobEntry *entry)
{
  for (size_t idx = 0; idx < entry->uop->getDependenciesLength(); ++idx) {
    RobEntry *waiting_entry =
        this->findEntryBySequenceNumber(entry->uop->getDependency(idx));

    bool is_waiting_entry_vector_dest_reg =
        waiting_entry->uop->getMicroOp()->getDestinationRegistersLength() &&
        Sim()->getDecoder()->is_reg_vector(
            waiting_entry->uop->getMicroOp()->getDestinationRegister(0));
    if (is_waiting_entry_vector_dest_reg &&
        (waiting_entry->uop
             ->isReserveInst() || // 低優先度の命令に依存する命令はLPIQに入れる
         waiting_entry->uop
             ->isStrongPriorityInst())) { // レイテンシが長いであろう超高優先度命令に依存する命令はLPIQに入れる
      entry->uop->setReserveInst();
      // RESERVE_DEBUG_PRINTF("Set Reserve Priority PC=%08lx, uop_idx=%ld %s\n",
      //                 entry->uop->getMicroOp()->getInstruction()->getAddress(),
      //                 entry->uop->getSequenceNumber(),
      //                 entry->uop->getMicroOp()->toShortString().c_str());
      break;
    }
  }
}

/*
 * 優先度の伝搬などの制御を行う
*/
void RobTimer::manageInstructionReserveVecPriority(RobEntry *entry)
{
  UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();

  // 自分のエントリが優先命令さ削除対象キューに入っていれば、削除する
  RemovePriorityQueue(entry);

  PriorityManager::inst_priority_t priority = m_priority_manager->getPriority(entry_pc);
  if (priority == PriorityManager::inst_priority_t::High) {
    entry->uop->setStrongPriorityInst();
    // PropagateHighPriorityBackward(entry->uop->getMicroOp());
  } else if (priority == PriorityManager::inst_priority_t::Reserve) {
    entry->uop->setReserveInst();
  } else {
    PropagatePriorityFromForward(entry);
  }
}

void RobTimer::manageInstructionReserveVecAll(RobEntry *entry)
{
  if (entry->uop->getMicroOp()->getDestinationRegistersLength() &&
      Sim()->getDecoder()->is_reg_vector(
          entry->uop->getMicroOp()->getDestinationRegister(0))) {
    entry->uop->setReserveInst();
  }
}

/*
 * ParOOOの場合の優先度の伝搬などの制御を行う
*/
void RobTimer::manageInstructionParOOO(RobEntry *entry)
{
  UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();

  // 自分のエントリが優先命令の削除対象キューに入っていれば、削除する
  RemovePriorityQueue(entry);

  // RESERVE_DEBUG_PRINTF ("manageIsntructionPAROOO() PC=%08lx\n", entry_pc);
  // m_backward_dep_tableに自分のPCが含まれていれば、優先命令化する。
  if (std::find(m_backward_dep_table.begin(), m_backward_dep_table.end(), entry_pc) != m_backward_dep_table.end()) {
    m_priority_manager->setPriority(entry_pc, PriorityManager::inst_priority_t::High);
    m_priority_manager->AddHighInst(entry_pc);
    entry->uop->setStrongPriorityInst();
    RESERVE_DEBUG_PRINTF ("%ld: Priority backpropagation: PC=%08lx %s\n",
                     now.getCycleCount(), entry_pc, entry->uop->getMicroOp()->getInstruction()->getDisassembly().c_str());
    m_backward_dep_table.erase(std::remove(m_backward_dep_table.begin(), m_backward_dep_table.end(), entry_pc), m_backward_dep_table.end());
    // PropagateHighPriorityBackward(entry->uop->getMicroOp());
  }

  PriorityManager::inst_priority_t priority = m_priority_manager->getPriority(entry_pc);
  if (priority == PriorityManager::inst_priority_t::High) {
    // 優先度の伝搬:
    // 自分が即時割り当ての命令であれば、自分が依存している命令も即時割り当ての命令でなければならない
    entry->uop->setStrongPriorityInst();
    // PropagateHighPriorityBackward(entry);
  } else if (priority == PriorityManager::inst_priority_t::Reserve) {
    entry->uop->setReserveInst();
  } else {
    // Reserveの伝搬
    // 自分に依存している命令がReserveならば、自分もReserveになる
    PropagatePriorityFromForward(entry);
  }
}


/*
 * Staticモードの命令の伝搬処理
*/
void RobTimer::manageInstructionStatic (RobEntry *entry)
{
  UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
  if (!entry->uop->getMicroOp()->isVector()) {
    return;
  }
  PriorityManager::inst_priority_t priority = m_priority_manager->getPriority_Static(entry_pc);
  if (priority == PriorityManager::inst_priority_t::High) {
    entry->uop->setStrongPriorityInst();
  } else if (entry->uop->getMicroOp()->isVecMem()) {
    entry->uop->setStrongPriorityInst();
  } else {
    /* default: keep instruction priority as normal*/
    entry->uop->setReserveInst();
  }
}

/*
 * VecReserveNWindow:
 * ベクトル命令のリオーダリングを簡潔に管理する方法
 * - ループの各イテレーション内で全ベクトル命令をプログラムオーダで履歴に記録
 * - 分岐命令実行時に履歴をクリア（新しいイテレーションの開始）
 * - キャッシュミス率の評価はベクトルロード命令のみで行う
 * - 先頭からキャッシュミス率の悪いベクトルロード命令までの全ベクトル命令をリオーダリング対象とする
 * - それ以外のベクトル命令はインオーダ実行（Reserve）
 */
void RobTimer::manageInstructionNWindow (RobEntry *entry)
{
  const MicroOp *uop = entry->uop->getMicroOp();
  UInt64 entry_pc = uop->getInstruction()->getAddress();

  const SInt8 REBUILD_DOWNCOUNTER_INIT = 4;

  if (entry->uop->getMicroOp()->isBranch()) {
    // 1. Branch命令だと、Branchだということを覚えておく
    if (entry->uop->isLast()) {
      // 最後のuopの場合のみ、分岐命令として記録
      m_pending_branch_check = true;
      m_pending_branch_pc = entry_pc;
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Branch detected %08lx, waiting for next instruction\n",
      //         now.getCycleCount(), entry_pc);
    }

    // 4. 以降の分岐命令で、テーブルに入っていれば前方向と判断する
    bool is_backward_branch = (m_backward_branch_table.find(entry_pc) != m_backward_branch_table.end());

    if (is_backward_branch) {
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Forward branch executed %08lx: Trigger PC\n",
      //         now.getCycleCount(), entry_pc);
      UInt64 trigger_pc = 0;
      trigger_pc = m_mem_stats->getMinRebuildDowncounterPC();
      if (trigger_pc != 0) {
        // RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Trigger PC=%08lx (min_counter=%d)\n",
        //         now.getCycleCount(), trigger_pc, m_mem_stats->getRebuildDowncounter(trigger_pc));
        UpdateNWindowTriggerTable(trigger_pc); // 新しいトリガ命令を追加
      }
      m_reserve_nwindow_ordering_counter = 0; // リオーダリングを有効にする
    } else {
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Branch %08lx not confirmed as forward branch yet\n",
      //         now.getCycleCount(), entry_pc);
    }
    return;
  }

  // 2. 次の命令が来たときに、PCを比較する
  // 3. PCが前方向に戻っていれば、テーブルにBranch命令を登録する
  if (entry->uop->isFirst() && m_pending_branch_check) {
    // 待機中の分岐命令がある場合、PCを比較
    UInt64 branch_pc = m_pending_branch_pc;

    // PCが前方向に戻っていれば（現在の命令のPC < 分岐命令のPC）、前方向分岐として登録
    if (entry_pc < branch_pc) {
      m_backward_branch_table.insert(branch_pc);
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Confirmed forward branch %08lx -> %08lx\n",
      //         now.getCycleCount(), branch_pc, entry_pc);
    } else {
      // RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Confirmed backward branch %08lx -> %08lx\n",
      //         now.getCycleCount(), branch_pc, entry_pc);
    }
    // 判定が完了したので、クリア
    m_pending_branch_check = false;
  }

  // ベクトルロード命令の場合、キャッシュミス率をチェックしてダウンカウンタを初期化
  if (entry->uop->getMicroOp()->isVecLoad() && entry->uop->isLast()) {
    SInt8 counter = m_mem_stats->getSaturationCounter(entry_pc);
    RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: PC=%08lx(%ld) counter=%d, threshold=%d\n",
      now.getCycleCount(), entry_pc, entry->uop->getSequenceNumber(), counter, m_MISS_RATE_THRESHOLD);
    // 飽和カウンタが閾値以上の場合、そのPCのダウンカウンタを初期化（すぐには再構築しない）
    if (counter >= m_MISS_RATE_THRESHOLD &&
      m_nwindow_ino_trigger_table.find(entry_pc) == m_nwindow_ino_trigger_table.end()) {
      // 自分以外のダウンカウンタをクリア
      m_mem_stats->clearAllRebuildDowncounters();
      // ダウンカウンタの初期値を設定（4）
      m_mem_stats->setRebuildDowncounter(entry_pc, REBUILD_DOWNCOUNTER_INIT);
      RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: High miss-rate detected at PC=%08lx(%ld) (counter=%d, threshold=%d), initializing Downcounter to %d\n",
              now.getCycleCount(), entry_pc, entry->uop->getSequenceNumber(), counter, m_MISS_RATE_THRESHOLD, REBUILD_DOWNCOUNTER_INIT);
    } else if (counter < -m_MISS_RATE_THRESHOLD) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: PC=%08lx(%ld) counter=%d, threshold=%d, clear trigger table\n",
        now.getCycleCount(), entry_pc, entry->uop->getSequenceNumber(), counter, m_MISS_RATE_THRESHOLD);
      ClearNWindowTriggerTable(entry_pc);
      // テーブルから削除する際は、カウンタもリセットして状態を同期させる
      m_reserve_nwindow_ordering_counter = 0;
    }
  }

  // 命令が通過するたびに、すべてのPCのダウンカウンタ（値>0）をデクリメント
  if (uop->isLast()) {
    // すべてのPCのダウンカウンタ（値>0）をデクリメントし、0になったPCがあるかチェック
    std::pair<bool, UInt64> result = m_mem_stats->decrementAllRebuildDowncounters();
    bool any_reached_zero = result.first;
    UInt64 trigger_pc = result.second;

    // いずれかのPCのダウンカウンタが0になったら、リオーダリングリストを再構築
    if (any_reached_zero) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Downcounter reached zero for some PC, triggering rebuild at PC=%08lx\n",
              now.getCycleCount(), trigger_pc);
      UpdateNWindowTriggerTable(trigger_pc); // 新しいトリガ命令を追加
    }
  }

  if (m_nwindow_ino_trigger_table.find(entry_pc) != m_nwindow_ino_trigger_table.end()) {
    // ここから先のN命令は、リオーダリングを禁止する
    m_reserve_nwindow_ordering_counter = m_RESERVE_NWINDOW_ORDERING_COUNTER_INIT;
  } else if (m_reserve_nwindow_ordering_counter > 0) {
    // リオーダリング禁止
    entry->uop->setReserveInst();
    RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: PC=%08lx is Reserve (now window counter = %d)\n",
            now.getCycleCount(), entry_pc, m_reserve_nwindow_ordering_counter);

    if (uop->isVector() && uop->isLast()) {
      m_reserve_nwindow_ordering_counter--;
    }
  }
}

void RobTimer::UpdateNWindowTriggerTable(UInt64 pc)
{
  // 自分の近い範囲で、自分よりもPCの大きい命令が既に存在している場合には更新しない
  std::set<UInt64>::iterator it = m_nwindow_ino_trigger_table.begin();
  for (it = m_nwindow_ino_trigger_table.begin(); it != m_nwindow_ino_trigger_table.end(); ++it) {
    UInt64 table_pc = *it;
    if (table_pc != pc && (pc < table_pc) && (pc >= table_pc - 0x10)) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: PC=%08lx is already in trigger table, skip update\n",
                now.getCycleCount(), table_pc);
      return;
    }
  }

  // 自分の近い範囲で、自分よりもPCの小さい命令が存在している場合には、その命令を削除する
  it = m_nwindow_ino_trigger_table.begin();
  while (it != m_nwindow_ino_trigger_table.end()) {
     UInt64 table_pc = *it;
     if (table_pc != pc && (pc > table_pc) && (pc <= table_pc + 0x10)) {
        RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: PC=%08lx is already in trigger table, remove from trigger table\n",
                now.getCycleCount(), table_pc);
        it = m_nwindow_ino_trigger_table.erase(it);
     } else {
        it++;
     }
  }

  // 新しい命令を追加
  if (m_nwindow_ino_trigger_table.find(pc) == m_nwindow_ino_trigger_table.end()) {
     if (m_nwindow_ino_trigger_table.size() < 8) {
        m_nwindow_ino_trigger_table.insert(pc);
     } else {
         m_nwindow_ino_trigger_table.erase(m_nwindow_ino_trigger_table.begin());
         m_nwindow_ino_trigger_table.insert(pc);
     }
     // Trigger Tableが更新されたので、一覧を表示
     printNWindowTriggerTable();
  }
}

void RobTimer::printNWindowTriggerTable()
{
  RESERVE_DEBUG_PRINTF("%ld: VecReserveNWindow: Trigger Table contents (size=%zu): ",
          now.getCycleCount(), m_nwindow_ino_trigger_table.size());
  for (auto it = m_nwindow_ino_trigger_table.begin(); it != m_nwindow_ino_trigger_table.end(); ++it) {
     if (it != m_nwindow_ino_trigger_table.begin()) {
        RESERVE_DEBUG_PRINTF(", ");
     }
     RESERVE_DEBUG_PRINTF("%08lx", *it);
  }
  RESERVE_DEBUG_PRINTF("\n");
}

/*
 * entryをベースに、優先度の情報を伝搬させる：
 * result: Add => 自分が依存する命令も優先度を上げる
 * result: Remove => 自分に依存する命令の優先度を下げる
*/
void RobTimer::propagatePriInst (RobEntry *entry, pri_upd_result_t result)
{
  UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();

  // 優先度の伝搬:
  // 自分が即時割り当ての命令であれば、自分が依存している命令も即時割り当ての命令でなければならない
  RESERVE_DEBUG_PRINTF ("propagatePriInst() ");
  for (size_t idx = 0; idx < entry->uop->getInitialDependenciesLength(); ++idx) {
    RESERVE_DEBUG_PRINTF (" %ld", idx);
    RobEntry *waiting_entry =
        this->findEntryBySequenceNumber(entry->uop->getInitialDependency(idx));

    bool is_waiting_entry_vector_dest_reg =
        waiting_entry->uop->getMicroOp()->getDestinationRegistersLength() &&
        Sim()->getDecoder()->is_reg_vector(
            waiting_entry->uop->getMicroOp()->getDestinationRegister(0));

    if (is_waiting_entry_vector_dest_reg) {
      UInt64 wait_entry_pc =
          waiting_entry->uop->getMicroOp()->getInstruction()->getAddress();
      if (result == pri_upd_result_t::Added &&
          m_priority_manager->getPriority(wait_entry_pc) != PriorityManager::inst_priority_t::High) {
        m_priority_manager->setPriority(
            wait_entry_pc, PriorityManager::inst_priority_t::High);
        RESERVE_DEBUG_PRINTF (
            "%ld: Priority backpropagation: Strong propagated from "
            "PC=%08lx to PC=%08lx\n",
            now.getCycleCount(),
            entry_pc,
            waiting_entry->uop->getMicroOp()->getInstruction()->getAddress());
        propagatePriInst (waiting_entry, result);
      } else if (result == pri_upd_result_t::Removed &&
                 m_priority_manager->getPriority(wait_entry_pc) == PriorityManager::inst_priority_t::High) {
        m_priority_manager->setPriority(
            wait_entry_pc, PriorityManager::inst_priority_t::High);
        RESERVE_DEBUG_PRINTF (
            "%ld: Priority backpropagation: Strong propagated from "
            "PC=%08lx to PC=%08lx\n",
            now.getCycleCount(),
            entry_pc,
            waiting_entry->uop->getMicroOp()->getInstruction()->getAddress());
        propagatePriInst (waiting_entry, result);
      }
    }
  }
  RESERVE_DEBUG_PRINTF ("\n");
}
