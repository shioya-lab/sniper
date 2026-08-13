#include "rob_contention.h"
#include "rob_timer.h"
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <functional>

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
    if (m_cfg_default_inorder) {
      // (2026-07-12) 新機構 taint 記帳: この uop が「ミス本人(高ミス vec load)or ミスの子孫
      //   (ooo_dependency 付きソースを消費)」なら tainted=true にして in-flight count に +1。
      //   flow analysis の後に評価する(判定は count の +1 前の値を使うので順序が重要)。
      DynamicMicroOp *u = entry->uop;
      bool tainted = false;
      if (u->getMicroOp()->isVecLoad()) {
        UInt64 lpc = u->getMicroOp()->getInstruction()->getAddress();
        // ミス飽和 または 選択的 in-order 学習で trigger 相当=tainted。
        if (m_cfg_dino_miss_trigger && m_mem_stats->getSaturationCounter(lpc) >= m_MISS_RATE_THRESHOLD) {
          // ① ミス飽和トリガ。default_inorder_miss_trigger=false で無効化できる
          //   (「⑤ 選択的in-order だけで同等性能か」を検証するため)。
          tainted = true;
        }
        else if (m_cfg_default_inorder && getDinoScore(lpc) >= m_dino_add_thresh) {
          // (2026-07-19) selective-inorder 機構(利用率版の精密化): ポート idle gap + ready-but-InO-blocked-long を
          //   満たすと学習された PC を OoO 化。axpy(自ストールで空く)を ready-blocked 条件で除外。
          tainted = true;
          m_dino_ooo_adds++;
        }
      }
      if (!tainted) {
        for (uint32_t i = 0; i < u->getMicroOp()->getSourceRegistersLength(); i++) {
          dl::Decoder::decoder_reg s = u->getMicroOp()->getSourceRegister(i);
          if (Sim()->getDecoder()->is_reg_vector(s) && registerDependencies->hasOooDependency(s)) { tainted = true; break; }
        }
      }
      entry->tainted = tainted;
      if (tainted) m_inflight_tainted_count++;
    }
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

// (2026-07-11) シャドウ直接マップ表で「size=m_trigger_hash_probe_size の direct-mapped 表なら
//   衝突するか」を、実挙動(deque)を変えずに計測する。install(新規登録)の度に呼ぶ。
void RobTimer::probeTriggerHashShadow(UInt64 pc)
{
  size_t idx = std::hash<UInt64>{}(pc) % m_trigger_hash_probe_size;
  m_trigger_hash_lookups++;
  if (m_trigger_hash_shadow[idx] != 0 && m_trigger_hash_shadow[idx] != pc)
    m_trigger_hash_collisions++;   // 別 PC が既に同 index を占有 = 衝突
  m_trigger_hash_shadow[idx] = pc;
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
      // 旧: ここで全エントリの hit_history を一括クリアしていた(backedge=区間境界で即消し)。
      // (2026-07-11) recency aging counter 化に伴い撤去。最近性は下のベクトル命令デコード
      //   毎の -1 減衰で表現し、backedge には依存しない。

      // (2026-07-13) backedge-recency-clear(config gated, 既定 true):
      //   後方分岐(loop back-edge)で全エントリの recency を 0 にクリアする。aging 撤去に伴い
      //   recency の reset 経路はこれに一本化(発火で MAX → back-edge で 0)。
      //   祖先無効化(recency>0 のトリガを抑制)の対象を「現在の反復内で実行済」に厳密化する狙い。
      //   sssp の同一反復内・独立 gather(du=distance[u] 外側 / dv=distance[neighbor] 内側)が
      //   反復を跨いだ recency>0 で相互抑制されてしまう誤抑制を、反復境界(backedge)で断ち切る。
      //   backedge 判定は ParOOO2 と同じ後方分岐学習表(m_backward_branch_table)を再利用。
      if (m_cfg_backedge_recency_clear) {
        UInt64 br_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
        m_pending_branch_check = true;
        m_pending_branch_pc = br_pc;
        if (m_backward_branch_table.find(br_pc) != m_backward_branch_table.end()) {
          for (auto &e : m_regflow_ino_trigger_table) e.recency = 0;
          m_trigger_backedge_recency_clears++;
        }
      }
    }
    return;
  }

  // (2026-07-12) backedge-recency-clear: 分岐の次命令(isFirst)で後方分岐を学習。
  //   entry_pc < branch_pc なら直前分岐は後方分岐(loop back-edge)。ParOOO2 と同じ手順。
  if (m_cfg_backedge_recency_clear && entry->uop->isFirst() && m_pending_branch_check) {
    UInt64 entry_pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
    if (entry_pc < m_pending_branch_pc) {
      m_backward_branch_table.insert(m_pending_branch_pc);
    }
    m_pending_branch_check = false;
  }

  // (2026-07-13) recency aging(per-ベクトル命令 -1 減衰)は撤去。
  //   recency の reset は loop back-edge での一括クリア(backedge-recency-clear, 既定有効)に一本化。
  //   → recency は「発火で MAX セット → 反復境界(back-edge)で 0 クリア」= 現在の反復内で発火済みか、を表す。

  // trigger table への登録判定。vec load(ミス飽和 or ⑤ポート空き)に加え、
  //   (2026-07-22) arith 有効時はベクトル演算も⑤ポート空きで登録対象にする(ポリシーA)。
  const bool _is_vec_arith_cand = m_cfg_dino_arith &&
      entry->uop->getMicroOp()->isVector() && !entry->uop->getMicroOp()->isVecMem();
  if ((entry->uop->getMicroOp()->isVecLoad() || _is_vec_arith_cand) && entry->uop->isLast()) {
    UInt64 pc = entry->uop->getMicroOp()->getInstruction()->getAddress();
    // ミス飽和カウンタは vec load のみ有効(演算は -128 相当で①は成立しない)
    SInt8 counter = entry->uop->getMicroOp()->isVecLoad()
                    ? m_mem_stats->getSaturationCounter(pc) : (SInt8)(-128);
    // (2026-07-13) trigger table メンバシップのヒステリシス(config gated, 既定 false):
    //   閾値を跨ぐだけ(±2)で振動する bimodal load が add/hit-removal を反復して table を churn
    //   する(pr_web: adds/removals ~1626)のを防ぐため、有効時は add/miss検出/hit-removal を
    //   飽和端 ±4 に広げる。steady load は元々 ±4 に張り付くので挙動ほぼ不変、閾値跨ぎの振動のみ抑制。
    SInt8 miss_thr = m_cfg_trigger_hyst ? (SInt8)4 : m_MISS_RATE_THRESHOLD;
    // Saturation Counterが閾値以上の場合はキャッシュミスと判定
    // (2026-07-22) trigger 候補 = ①ミス飽和 または ⑤ポート空き学習。
    //   ⑤ を trigger table に載せることで、既存の ignore(祖先無効化)/recency/フラグ伝播を
    //   そのまま再利用できる。狙いの形:
    //     vluxei(ギャザー)がポート空きで trigger 化 → 上流の vle を ignore
    //     → vle/vsll は OoO のまま(アドレス計算を先行させる)
    //     → vluxei 以降は子孫として in-order(レジスタ節約)
    //   直接 setOooDependency を呼ぶ実装では ignore が働かず、上流 vle が trigger のまま残って
    //   vsll/vluxei が道連れで in-order に落ちていた。
    const bool _dino_trigger = (m_cfg_default_inorder && getDinoScore(pc) >= m_dino_add_thresh);
    if ((m_cfg_dino_miss_trigger && counter >= miss_thr) || _dino_trigger) {
      RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: High miss-rate detected at PC=%08lx(SeqID=%ld) (counter=%d, threshold=%d)\n",
              now.getCycleCount(), pc, entry->uop->getSequenceNumber(), counter, m_MISS_RATE_THRESHOLD);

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
      if (depends_on_trigger) {  // (2026-07-13) 祖先無効化(ignore)は常時有効。ReserveFlow/default_inorder 両モード共通(上流トリガ vle を ignore し index 計算 vsll を OoO に保つ)。
        auto found_it = std::find_if(
            m_regflow_ino_trigger_table.begin(),
            m_regflow_ino_trigger_table.end(),
            [pc](const regflow_trigger_entry_t &entry) { return entry.pc == pc; });
        if (found_it != m_regflow_ino_trigger_table.end()) {
          for (auto it = m_regflow_ino_trigger_table.begin(); it != found_it; ++it) {
            if (it->recency > 0) {
              m_trigger_suppress_recency_nonzero++;
              it->ignore = true;
              m_dbg_ignored[it->pc]++;   // (2026-07-23) この PC が祖先無効化で ignore された
              m_trigger_ignore_set++;
              RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Setting ignore flag for PC=%08lx by PC=%08lx\n",
                      now.getCycleCount(), it->pc, pc);
            } else {
              m_trigger_suppress_recency_zero++;  // decay で 0 化 → 抑制されなかった祖先候補(旧 hit_history なら抑制)
            }
          }
        }
      }
    }
    // (2026-07-12) item-C hit block(counter<=-threshold で inorder_ok=true にする経路)を撤去。

    // (2026-07-21) ここが trigger table への実際の登録。185 行の ignore 設定ブロックとは
    //   独立した if なので、こちらにも gate が要る(片方だけでは trigger_table_adds が変わらない)。
    if (((m_cfg_dino_miss_trigger && counter >= miss_thr) || _dino_trigger) &&
        std::none_of(m_regflow_ino_trigger_table.begin(),
                     m_regflow_ino_trigger_table.end(),
                     [pc](const regflow_trigger_entry_t &entry) { return entry.pc == pc; })) {
      // PCをテーブルに追加（OoO実行の条件開始のトリガとして、無視フラグはfalse）
      if (m_regflow_ino_trigger_table.size() >= m_trigger_table_size) {
        // テーブルが満杯の場合、古いPCを削除（FIFOで先頭を削除）
        UInt64 removed_pc = m_regflow_ino_trigger_table.front().pc;
        m_regflow_ino_trigger_table.pop_front();
        m_trigger_table_evictions++;
        RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Table full, removing oldest PC=%08lx(SeqID=%ld) (table size before removal: %zu)\n",
                now.getCycleCount(), removed_pc, entry->uop->getSequenceNumber(), m_regflow_ino_trigger_table.size() + 1);
      }
      m_regflow_ino_trigger_table.push_back({pc, false, 0, _dino_trigger && !(m_cfg_dino_miss_trigger && counter >= miss_thr), false, 0, false});  // dino_origin / deactivated=false / sat_hits=0 / sat_deact=false
      m_trigger_table_adds++;
      // (2026-07-22) 由来を記録: ①ミス飽和が成立していれば miss、そうでなく⑤のみなら dino
      if (m_cfg_dino_miss_trigger && counter >= miss_thr) m_dbg_add_by_miss[pc]++;
      else if (_dino_trigger)                             m_dbg_add_by_dino[pc]++;
      probeTriggerHashShadow(pc);
      RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Added PC=%08lx(SeqID=%ld) to table (table size: %zu)\n",
              now.getCycleCount(), pc, entry->uop->getSequenceNumber(), m_regflow_ino_trigger_table.size());
      for (auto it = m_regflow_ino_trigger_table.begin(); it != m_regflow_ino_trigger_table.end(); ++it) {
        RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Table: PC=%08lx(IgnoreFlag=%d, Recency=%d)\n",
                now.getCycleCount(), it->pc, it->ignore, (int)it->recency);
      }
    }

    // (2026-07-25) 非アクティブ化モードの再アクティブ化: hit-deactivate で ignore=true になったエントリが
    //   再びミス優勢(counter>=miss_thr)になったら ignore=false で active trigger に戻す。add 経路は
    //   none_of(present) ガードで既存エントリを弾くため、再活性はここで別途行う。ミス駆動のみ対象なので
    //   キャッシュヒットする上流 vle(dino由来)は再活性されず ignore=true(抑制)を維持する。
    if (m_cfg_hit_removal_deactivate && m_cfg_dino_miss_trigger && counter >= miss_thr) {
      auto react = std::find_if(m_regflow_ino_trigger_table.begin(), m_regflow_ino_trigger_table.end(),
                                [pc](const regflow_trigger_entry_t &e){ return e.pc == pc; });
      // hit-deactivate 由来(deactivated=true)のエントリのみ再活性。祖先無効化された vle(deactivated=false)は
      //   ミスしても復活させない=抑制維持。
      if (react != m_regflow_ino_trigger_table.end() && react->ignore && react->deactivated) {
        react->ignore = false;
        react->deactivated = false;
      }
    }

    // (2026-07-13) hit-based demotion(既定 true): PC がヒット優勢(counter <= -threshold)に
    //   転じたら trigger table から削除する。これが本来の設計意図。
    //   一過性のミスバースト(例: HPCG 0x1cf4c は 99% ヒットだが 13連続コールドミスで一時的に
    //   飽和カウンタが閾値超え → 登録)で誤登録された規則ストリーム/低ミス load を、ヒット定常に
    //   戻ったら降格する。従来は FIFO evict しか除去経路が無く、誤登録が永続していた。
    //   これが無いと DINOPORT(ミス指標排除)で「⑤ポート空きで登録 → ①ミス飽和で即削除」の
    //   churn が起き、登録が維持されない(hpcg: adds 2,869,787 に対し hit_removals 2,869,785)。
    //   エントリが即座に消えるため ignore(祖先無効化)を立てる相手も居なくなっていた。
    if (m_cfg_dino_miss_trigger && m_cfg_trigger_hit_removal &&
        counter <= -(SInt8)m_cfg_hit_removal_threshold) {
      auto rm = std::find_if(m_regflow_ino_trigger_table.begin(),
                             m_regflow_ino_trigger_table.end(),
                             [pc](const regflow_trigger_entry_t &entry) { return entry.pc == pc; });
      if (rm != m_regflow_ino_trigger_table.end()) {
        // (2026-07-13) ignore-aware hit-removal(config gated, 既定 false):
        //   Level A: ignore 中(=上流トリガとして gather に無効化された vle。index 計算を OoO に
        //     保つための抑制状態)のエントリは hit-removal しない。churn で ignore が剥がれ index
        //     計算が in-order 化する pr/sssp 劣化を防ぐ。
        //   Level B2: 削除するエントリが gather(flagged vreg を消費=上流 vle の出力に依存)なら、
        //     それが ignore した近傍(recency>0=同一反復で発火した)vle の ignore を解除する。gather が
        //     去った後も stale な抑制が残らないよう、recency で紐付けて局所解除(back-edge 一括解除の
        //     B1 は毎反復先頭で抑制が飛ぶので不採用)。
        if (rm->dino_origin) {
          // (2026-07-22) ⑤ポート空き由来の trigger は hit-removal(ミス駆動)の対象外。
          //   hit-removal は「ミスと思ったらヒットだった」PC を消す機構であり、ポートの空きで
          //   登録した trigger をヒット判定で消すのは筋違い(hpcg: vluxei が⑤で60万回登録される
          //   端から①のhit-removalで全削除され、上流 vle が trigger のまま vsll/vluxei を
          //   in-order に道連れにしていた)。
        } else if (m_cfg_trigger_hit_removal_ignore_aware && rm->ignore) {
          // Level A: 抑制中は保持(削除しない)
        } else if (m_cfg_hit_removal_deactivate) {
          // (2026-07-25) 非アクティブ化モード: erase せず ignore=true にする。erase→re-add の churn で
          //   上流 vle の ignore(祖先無効化)状態が失われ、vle が active trigger のまま index 計算
          //   (vsll/vluxei)を in-order 化する pr_web 病理を断つ。再びミス優勢になれば add 経路で再活性。
          //   un-ignore(Level B'')は走らせない(エントリは去らないので他の抑制を剥がす必要が無い)。
          rm->ignore = true;
          rm->recency = 0;
          rm->deactivated = true;   // hit-removal 由来の非アクティブ化(祖先無効化と区別)。再活性対象。
          m_trigger_table_hit_removals++;
          m_dbg_hit_rm[pc]++;
        } else {
          if (m_cfg_trigger_hit_removal_ignore_aware) {
            // Level B''(recency ゲート撤去): 任意の hit-removal 時に、ignore=true のエントリを un-ignore。
            //   旧 B'(recency>0 && ignore)はバグだった: ignore を立てられたエントリは以後 trigger 発火
            //   しないため recency がセットされず、back-edge で recency=0 に張り付く。その結果 recency>0 &&
            //   ignore が(同一反復の狭い窓以外)成立せず、ignore-clear が一度も発火していなかった。
            //   ignore の解除が目的なので recency ゲートを外し ignore だけで消す。
            for (auto &e : m_regflow_ino_trigger_table) {
              if (e.pc != pc && e.ignore) {
                e.ignore = false;
                m_trigger_ignore_cleared_on_gather_removal++;
              }
            }
          }
          m_regflow_ino_trigger_table.erase(rm);
          m_trigger_table_hit_removals++;
          m_dbg_hit_rm[pc]++;   // (2026-07-22) hit-removal を PC 別に
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Hit-demotion, removing PC=%08lx (counter=%d <= -%d)\n",
                  now.getCycleCount(), pc, counter, (int)m_MISS_RATE_THRESHOLD);
        }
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
  // (2026-07-30) util_gate v9(二重カウンタ): 登録は ① dino score(GAP で +1)で行い、解放は
  //   別建ての ② sat-deactivate カウンタで行う。dino_origin エントリが「両ポート飽和」下でヒット
  //   するたび sat_hits++、閾値(m_util_sat_deact_hits)超で sat_deact=true にして発火を止める(=解放)。
  //   自然な解除条件が無いので周期再プローブ(下)で sat_deact を一斉クリアし再判定する。
  // (2026-07-30) util_gate: RMT ビット(OoO依存フラグ)参照で「依存により明示的に in-order 化」
  //   されている命令 = OoO 領域(reordering-end)の子孫。これは port-slack trigger でも
  //   OoO にしない(hpcg の gather 子孫の過剰 OoO=+11.7% を防ぐ)。
  bool _src_dep_inorder = false;
  if (m_cfg_util_gate && m_cfg_dep_exclude) {
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); i++) {
      dl::Decoder::decoder_reg sr = entry->uop->getMicroOp()->getSourceRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(sr) && registerDependencies->hasOooDependency(sr)) { _src_dep_inorder = true; break; }
    }
  }
  // ② sat-deactivate(build8 は OFF=m_cfg_sat_deact false): 飽和下で dino_origin エントリがヒットしたら
  //    加算し、閾値で deactivate。axpy VLDQ 浪費対策の実験機能。build8 性能は exclusion のみで達成。
  if (m_cfg_util_gate && m_cfg_sat_deact && it != m_regflow_ino_trigger_table.end() && it->dino_origin &&
      !it->sat_deact && portsSaturated()) {
    if (++it->sat_hits >= (UInt32)m_util_sat_deact_hits) {
      it->sat_deact = true;
      m_dbg_ps_sat++;
    }
  }
  // 周期再プローブ: reprobe_period ヒットごとに全 sat_deact を解除し sat_hits をリセット(再判定)。
  if (m_cfg_util_gate && m_cfg_sat_deact && ++m_util_reprobe_ctr >= (UInt64)m_util_reprobe_period) {
    m_util_reprobe_ctr = 0;
    for (auto &e : m_regflow_ino_trigger_table) { e.sat_deact = false; e.sat_hits = 0; }
  }
  if (it != m_regflow_ino_trigger_table.end() &&
      !it->ignore &&  // 無視フラグが立っていない（false）場合のみ
      !_src_dep_inorder &&  // util_gate: 依存 in-order 化(RMT フラグ付きソース)の子孫は fire しない
      (!m_cfg_util_gate || !it->sat_deact) &&  // ② 飽和 deactivate されたエントリは発火させない(=解放)
      entry->uop->getMicroOp()->getDestinationRegistersLength() > 0) {
    m_dbg_fire[pc]++;   // (2026-07-22) この PC が trigger として発火

   {  // (2026-07-12) item-C の inorder_ok 自己in-order分岐を撤去。trigger-roll(miss-trigger)本体のみ残す。

    bool has_ooo_dependency = false;
    for (uint32_t i = 0; i < entry->uop->getMicroOp()->getSourceRegistersLength(); i++) {
      dl::Decoder::decoder_reg source_reg = entry->uop->getMicroOp()->getSourceRegister(i);
      if (Sim()->getDecoder()->is_reg_vector(source_reg) &&
          registerDependencies->hasOooDependency(source_reg)) {
        has_ooo_dependency = true;
      }
    }

    if (has_ooo_dependency) {  // (2026-07-13) 祖先無効化(ignore)は常時有効。ReserveFlow/default_inorder 両モード共通。
      for (auto older = m_regflow_ino_trigger_table.begin(); older != m_regflow_ino_trigger_table.end(); ++older) {
        if (older == it) {
          continue;
        }
        if (older->recency > 0) {
          m_trigger_suppress_recency_nonzero++;
          older->ignore = true;
          m_dbg_ignored[older->pc]++;   // (2026-07-23) この PC が祖先無効化で ignore された
          m_trigger_ignore_set++;
          RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: Setting ignore flag for PC=%08lx(SeqID=%ld) (older entry)\n",
                  now.getCycleCount(), older->pc, entry->uop->getSequenceNumber());
        } else {
          m_trigger_suppress_recency_zero++;  // decay で 0 化 → 抑制されなかった祖先候補
        }
      }
    }

    it->recency = RECENCY_MAX;
    m_trigger_recency_reset++;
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
    // (2026-07-25) recency は「発火したか」でなく「最近実行されたか」を表すべき。ignore でも
    //   tag hit(テーブルに在り命令が到来)した以上、この PC は最近実行された祖先候補なので recency を
    //   張り直す。これで抑制された vle が実行され続ける限り recency>0 を維持でき、gather 離脱時の
    //   recency>0 un-ignore が正しく機能する(旧: 発火時のみ reset だったため ignore 中は recency=0 に
    //   張り付き、recency ゲートの un-ignore が発火しなかった)。
    it->recency = RECENCY_MAX;
    m_trigger_recency_reset++;
    RESERVE_DEBUG_PRINTF("%ld: VecReserveFlow: PC=%08lx(SeqID=%ld) is in table but ignored (recency refreshed, fall-through to dataflow recompute)\n",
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

  // (2026-07-23) 上界測定: 免除 PC は絶対に in-order 化しない(常時 OoO)。
  //   in-order 化の是非を切り分けるため、この PC だけ BASE 相当(OoO)にする。
  //   dest フラグの再計算(下の isLast ブロック)は正常経路に任せ、
  //   ここでは setReserveInst を「呼ばない」だけにして状態を壊さない。
  const bool _ooo_exempt = !m_dino_ooo_exempt_pcs.empty() &&
                           m_dino_ooo_exempt_pcs.count(pc_check);

  if (any_src_flagged) {
    if (!_ooo_exempt)
      entry->uop->setReserveInst();  // descendant(ミスの子孫)→ in-order(両モード共通)
  } else if (m_cfg_default_inorder && m_inflight_tainted_count == 0 && !_ooo_exempt) {
    // (2026-07-12) 新機構(default_inorder): 既定 in-order。
    //   ここに来るのは非trigger・非descendant の独立命令。in-flight にミス(本人 or 子孫)が無い
    //   (count==0)なら OoO にする意味がない(重ねる相手が居ない)ので in-order で電力節約。
    //   独立&count>0(ミス在flight中)は下の分岐に入らず=OoO のまま(独立命令でミスを追い越す)。
    entry->uop->setReserveInst();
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
