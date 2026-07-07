#include <unordered_map>
#include <fstream>
#include <cstdio>  // fopen/fclose/fprintf
#include <iomanip> // for hex formatting
#include "config.hpp"
#include "simulator.h"

#include "branch_predictor.h"
#include "pentium_m_indirect_branch_target_buffer.h"
#include "cbp2016/predictor.h"

class TageScL64kb final : public BranchPredictor
{
    UInt64 m_debug_pc;
    FILE *m_debug_fp;

public:
    TageScL64kb(String name, core_id_t core_id) : BranchPredictor(name, core_id)
       , m_debug_pc(strtol(Sim()->getCfg()->getStringArray("log/branch_debug_pc", 0).c_str(), nullptr, 16))
    {
        // デバッグファイル(tage_sc_l_64kb_debug.txt)は生成しない(無効化)。
        m_debug_fp = nullptr;
        (void)m_debug_pc;
    }

    virtual ~TageScL64kb ()
    {
        if (m_debug_fp) fclose(m_debug_fp);
        std::ofstream out("branch_mispredicts.csv");
        if (!out.is_open())
        {
            std::cerr << "Error: Could not open CSV file for writing.\n";
            return;
        }

        out << "ip,num_incorrect\n";

        for (const auto& [ip, count] : m_incorrect_per_ip)
        {
            out << "0x" << std::hex << ip << "," << std::dec << count << "\n";
        }

        out.close();

    }

    virtual bool predict(bool indirect, bool is_conditional, IntPtr ip, IntPtr target) override
    {
        if (indirect)
            return m_ibtb.predict(indirect, is_conditional, ip, target);
        // 無条件直接分岐(j / 直接 call 等)は常に taken。TAGE 条件予測器の状態(GI[]/HitBank)を
        // 触らず taken を返す。GetPrediction を呼ぶと条件テーブルを無条件分岐で汚染するため。
        if (!is_conditional)
            return true;
        return m_predictor.GetPrediction(ip);
    }

    virtual void update(bool predicted, bool actual, bool indirect, bool is_conditional, IntPtr ip, IntPtr target) override
    {
        updateCounters(predicted, actual);

        if (indirect)
        {
            // 間接分岐(return 含む)は GetPrediction を通っていない(predict() は m_ibtb 経由)。
            // ここで UpdatePredictor を呼ぶと、直前の別分岐の GetPrediction が残した GI[]/HitBank を
            // 流用して TAGE 条件テーブルを誤インデックスで上書き=汚染してしまう。
            // CBP2016 の作法どおり TrackOtherInst(履歴更新のみ・テーブル非学習)に回す。
            // 条件付き間接分岐(まれ)も含め、間接は履歴更新のみとする。
            OpType ot = is_conditional ? OPTYPE_JMP_INDIRECT_COND : OPTYPE_JMP_INDIRECT_UNCOND;
            m_predictor.TrackOtherInst(ip, ot, actual, target);
            m_ibtb.update(predicted, actual, indirect, is_conditional, ip, target);
        }
        else if (!is_conditional)
        {
            // 無条件直接分岐: 条件テーブルを学習させず、グローバル/パス履歴のみ更新する。
            // (旧実装は OPTYPE_JMP_DIRECT_COND 扱いで条件テーブルと履歴を汚染していた)
            m_predictor.TrackOtherInst(ip, OPTYPE_JMP_DIRECT_UNCOND, actual, target);
        }
        else
        {
            // 条件付き直接分岐のみ GetPrediction(predict 時)とペアで条件テーブルを学習。
            m_predictor.UpdatePredictor(ip, OPTYPE_JMP_DIRECT_COND, actual, predicted, target);
        }

        if (predicted != actual)
        {
            ++m_incorrect_per_ip[ip];
        }
        if (m_debug_fp && m_debug_pc == ip) {
            fprintf(m_debug_fp, "TAGE: IP=0x%lx, Target=0x%lx, Predicted=%d, Actual=%d, Result=%d\n", ip, target, predicted, actual, predicted == actual);
        }

    }

private:
    PREDICTOR m_predictor;
    PentiumMIndirectBranchTargetBuffer m_ibtb;

    std::unordered_map<IntPtr, uint64_t> m_incorrect_per_ip;
};
