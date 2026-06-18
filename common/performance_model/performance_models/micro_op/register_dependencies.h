#ifndef __REGISTER_DEPENDENCIES_H
#define __REGISTER_DEPENDENCIES_H

#include "fixed_types.h"
#include <decoder.h>

//extern "C" {
//#include <xed-reg-enum.h>
//}

class DynamicMicroOp;

class RegisterDependencies {
private:
    // Array containing the sequence number of the producers for each of the registers.
    // FIXME Depending on the architecture we may have too many elements
    // Not easy to get last element statically with the library
  uint64_t producers[280];  //XED_REG_LAST;
  uint64_t producerLength[280];
  
  // 新規追加（ベクトルレジスタのみ使用、1エントリあたり1ビット）
  bool ooo_dependency[280];  // 1ビットフラグ、OoO実行を行う命令への依存を示す、ベクトルレジスタのみ使用（無視条件は外部で設定）

  // consume-based clear プロトタイプ (2026-06-17)
  bool consumed[280];        // 消費ビット: flag付きレジスタがconsumerに読まれたら立つ（即クリアせず分岐でまとめてクリア＝多重consumer対応）
  // idle方式の全クリア安全網: per-reg ageでなく単一カウンタ。
  // flagのset/consume（意味のある状態変化）があった分岐区間ではidle_ageを0に、無ければ+1。
  // 閾値超=ベクトルフラグ機構がidle=その領域を抜けた、とみなし全クリアで残骸回収。HWはカウンタ1本+比較器1個。
  bool m_flag_activity;      // 前回分岐以降に set/consume があったか（sticky）
  uint32_t m_idle_age;       // flagアクティビティが無いまま経過した分岐数

  // --- 計装専用 (2026-06-17): consume機構の内部挙動。性能には影響しない ---
  uint32_t stat_set_epoch[280];  // フラグをsetした分岐epoch（生存期間=分岐数 算出用）
  uint64_t m_stat_epoch;         // commit毎に+1する統計epoch

public:
  // 計装カウンタ（rob_timer から stats 登録するため public）
  uint64_t stat_consume_marks   = 0;  // consumed が false→true になった回数
  uint64_t stat_branch_pclear   = 0;  // 分岐で部分clear(>=1本解放)したイベント数
  uint64_t stat_idle_clear      = 0;  // idleで全clearしたイベント数
  uint64_t stat_regs_freed      = 0;  // 全clearイベント通算で解放したフラグ本数
  uint64_t stat_clear_events    = 0;  // clearイベント総数(部分+idle, 解放本数の母数)
  uint64_t stat_branches        = 0;  // commitOooClearOnBranch 呼び出し回数
  uint64_t stat_live_sum        = 0;  // 各分岐時点の生存フラグ数の総和(平均算出用)
  uint64_t stat_live_max        = 0;  // 生存フラグ数の最大
  uint64_t stat_life_sum        = 0;  // フラグ生存期間(分岐数)の総和
  uint64_t stat_life_max        = 0;  // 生存期間の最大
  uint64_t stat_life_count      = 0;  // 生存期間サンプル数(=clearされたフラグ本数)

  RegisterDependencies();

  void setDependencies(DynamicMicroOp& microOp, uint64_t lowestValidSequenceNumber);
  uint64_t peekProducer(dl::Decoder::decoder_reg reg, uint64_t lowestValidSequenceNumber);

  void clear();
  
  // 新規追加メソッド（フラグ設定・取得機能のみ、条件判定は外部で行う）
  void setOooDependency(dl::Decoder::decoder_reg reg);  // OoO実行依存フラグを設定（1ビット）
  bool hasOooDependency(dl::Decoder::decoder_reg reg);  // OoO実行依存フラグをチェック
  void clearOooDependency(dl::Decoder::decoder_reg reg);  // OoO実行依存フラグをクリア
  void clearAllOooDependency();  // すべてのベクトルレジスタのOoO実行依存フラグをクリア

  // consume-based clear プロトタイプ (2026-06-17)
  void markOooConsumed(dl::Decoder::decoder_reg reg);  // consumerが読んだflag付きレジスタに消費ビットを立てる
  void commitOooClearOnBranch(uint32_t max_age);       // 分岐で「消費済み」or「max_age分岐以上未消費」のflagをクリアしepochを進める
};

#endif /* __REGISTER_DEPENDENCIES_H */
