#pragma once

#include "interval_timer.h"
#include "stats.h"

#include <unordered_map>
#include <deque>
#include <cstdint>
#include <cstdio>
#include <cstddef>
#include <functional>

#define MEMSTATS_DEBUG_PRINTF(...) { if (*enable_rob_timer_log && now->getCycleCount() >= *rob_start_cycle) { fprintf(stderr, __VA_ARGS__); }}

class MemStatsManager {
private:

    ComponentTime *now;

    bool *enable_rob_timer_log;
    UInt64 *rob_start_cycle;

    std::size_t m_max_capacity = Sim()->getCfg()->getInt("perf_model/core/rob_timer/miss_stats_size");

    // (2026-07-12) 飽和カウンタのパラメータ。既定=対称/公平(miss+1 / hit-1 / 範囲±4 / 閾値2)
    //   = 従来動作(クロスオーバー miss率 50%)。RobTimer が default_inorder 時のみ
    //   非対称値(miss+4 / hit-1 / 範囲±8)を setCounterParams で注入する。
    //   非対称のクロスオーバー miss率 r* = hit_step/(miss_step+hit_step)。miss+4/hit-1 なら 20%。
    SInt8 m_sat_miss_step  = 1;
    SInt8 m_sat_hit_step   = 1;
    SInt8 m_sat_cmax       = 4;   // 上限(下限は -m_sat_cmax)
    SInt8 m_sat_threshold  = 2;

    // struct MemStats {
    //     std::deque<UInt64> latencies; // 過去の遅延を記録するデータ構造
    // };
    // std::unordered_map<UInt64, MemStats> m_mem_stats;

    struct MemHitSatCounter {
        UInt64 pc = 0;
        SInt8 scounter = 0;
        SInt8 rebuild_downcounter = 0;  // PCごとのリオーダリングリスト再構築用ダウンカウンタ
    };
    std::unordered_map<std::size_t, MemHitSatCounter> m_mem_stats;

    // ハッシュ関数
    std::size_t hashPC(UInt64 pc) const {
        return std::hash<UInt64>{}(pc) % m_max_capacity;
    }

public:
    MemStatsManager (ComponentTime *now, bool *enable_rob_timer_log, UInt64 *rob_start_cycle) {
        this->now = now;
        this->enable_rob_timer_log = enable_rob_timer_log;
        this->rob_start_cycle = rob_start_cycle;
    }

    ~MemStatsManager() {
        std::cout << "-------------------\n";
        std::cout << "Memory Latency Statistics\n";
        std::cout << "-------------------\n";
        for (const auto& mem : m_mem_stats) {
            const auto& scounter = mem.second.scounter;

            // 統計の出力
            fprintf(stderr, "Hash=%zu (PC=%08lx) : Count=%d\n",
                    mem.first, mem.second.pc, scounter);
        }
    }

    // (2026-07-12) 飽和カウンタのパラメータを注入(RobTimer が default_inorder 時のみ呼ぶ)。
    //   呼ばなければ既定(1/1/4/2 = 対称・公平)のまま。
    void setCounterParams(int miss_step, int hit_step, int cmax, int threshold) {
        m_sat_miss_step = (SInt8)miss_step;
        m_sat_hit_step  = (SInt8)hit_step;
        m_sat_cmax      = (SInt8)cmax;
        m_sat_threshold = (SInt8)threshold;
    }

    void Remove (UInt64 pc) {
        std::size_t hash = hashPC(pc);
        m_mem_stats.erase(hash);
    }

    /*
     * Check and update saturation counter for cache hit/miss
     *
     * @param pc: PC of the instruction
     * @param is_hit: true if the memory access hit in cache (not DRAM). 純キャッシュ hit_where 信号。
     *   旧実装は latency<=4 で判定していたが、latency はメモリ待ち行列(queue_model)込みのため、
     *   待ち行列律速の load(実ヒットでも latency>4)を誤ってミス扱いし、トリガが振動していた。
     *   ここは hit_where ベース(getCacheHitWithinL2And, L1/L2=Hit)にして待ち行列の影響を除く (2026-07-07, item(A))。
     * @param miss: true if the memory access of the PC is high possibility MISS, it means saturated counter.
     * @return true if the saturation counter is updated,
     */
    bool Update (UInt64 pc, bool is_hit, bool &miss) {
        std::size_t hash = hashPC(pc);
        auto& stats = m_mem_stats[hash];

        // PCをセット（まだセットされていない場合、またはハッシュ衝突で異なるPCが入っている場合は更新）
        if (stats.pc == 0 || stats.pc != pc) {
            stats.pc = pc;
        }

        bool hit = is_hit;
        bool updated = false;
        SInt8 THRESHOLD = m_sat_threshold;
        SInt8 THRESHOLD_MAX = m_sat_cmax;
        if (m_sat_miss_step == 1 && m_sat_hit_step == 1) {
            // 対称(既定・公平, クロスオーバー miss率 50%): 従来アルゴリズムをビット同一で維持。
            if (hit) {
                if (stats.scounter != -THRESHOLD_MAX) {
                    if (stats.scounter == -THRESHOLD + 1) {
                        updated = true;
                    }
                    stats.scounter--;
                }
            } else {
                if (stats.scounter != THRESHOLD_MAX) {
                    if (stats.scounter == THRESHOLD - 1) {
                        updated = true;
                    }
                    stats.scounter++;
                }
            }
        } else {
            // 非対称(default_inorder 時・不公平): miss=+m_sat_miss_step / hit=-m_sat_hit_step。
            //   step が閾値を跨いで飛ぶため、miss 分類(>=THRESHOLD)の反転を before/after で検出する。
            //   クロスオーバー miss率 r* = hit_step/(miss_step+hit_step)。miss+4/hit-1 で 20%。
            SInt8 before = stats.scounter;
            int nv = (int)before + (hit ? -(int)m_sat_hit_step : +(int)m_sat_miss_step);
            if (nv >  THRESHOLD_MAX) nv =  THRESHOLD_MAX;
            if (nv < -THRESHOLD_MAX) nv = -THRESHOLD_MAX;
            stats.scounter = (SInt8)nv;
            updated = ((before >= THRESHOLD) != (stats.scounter >= THRESHOLD));
        }
        miss = stats.scounter >= THRESHOLD; // Saturation Counterが閾値以上でキャッシュ・ヒット率が低と判定
        return updated;
    }

    SInt8 getSaturationCounter(UInt64 pc) {
        std::size_t hash = hashPC(pc);
        auto it = m_mem_stats.find(hash);
        if (it == m_mem_stats.end()) {
            return 0;
        }
        return it->second.scounter;
    }

    // 容量制限を変更するメソッド
    void setMaxCapacity(std::size_t max_capacity) {
        m_max_capacity = max_capacity;
        // 既存のデータをクリア（新しいハッシュ範囲に合わせるため）
        m_mem_stats.clear();
    }

    // 現在の容量を取得
    std::size_t getCurrentSize() const {
        return m_mem_stats.size();
    }

    // 最大容量を取得
    std::size_t getMaxCapacity() const {
        return m_max_capacity;
    }

    // PCごとのリオーダリングリスト再構築用のダウンカウンタを初期化
    void setRebuildDowncounter(UInt64 pc, SInt8 value) {
        std::size_t hash = hashPC(pc);
        auto& stats = m_mem_stats[hash];
        stats.rebuild_downcounter = value;
    }


    // すべてのPCのリオーダリングリスト再構築用のダウンカウンタを初期化
    void clearAllRebuildDowncounters() {
        for (auto& pair : m_mem_stats) {
            auto& stats = pair.second;
            stats.rebuild_downcounter = 0;
        }
    }

    // PCごとのダウンカウンタを取得
    SInt8 getRebuildDowncounter(UInt64 pc) {
        std::size_t hash = hashPC(pc);
        auto it = m_mem_stats.find(hash);
        if (it == m_mem_stats.end()) {
            return 0;
        }
        return it->second.rebuild_downcounter;
    }

    // 最小ダウンカウンタのPCを取得
    UInt64 getMinRebuildDowncounterPC() {
        UInt64 min_pc = 0;
        SInt8 min_counter = 100;
        for (auto& pair : m_mem_stats) {
            auto& stats = pair.second;
            if (stats.rebuild_downcounter > 0 && stats.rebuild_downcounter < min_counter) {
                min_counter = stats.rebuild_downcounter;
                min_pc = stats.pc;
            }
        }
        return min_pc;
    }

    // すべてのPCのダウンカウンタ（値>0）をデクリメントし、0になったPCがあるかどうかを返す
    std::pair<bool, UInt64> decrementAllRebuildDowncounters() {
        bool any_reached_zero = false;
        UInt64 pc = 0;
        for (auto& pair : m_mem_stats) {
            auto& stats = pair.second;
            if (stats.rebuild_downcounter > 0) {
                stats.rebuild_downcounter--;
                if (stats.rebuild_downcounter == 0) {
                    any_reached_zero = true;
                    pc = stats.pc;
                }
            }
        }
        return std::make_pair(any_reached_zero, pc);
    }

};
