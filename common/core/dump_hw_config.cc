#include "dump_hw_config.h"
#include "stats.h"
#include "config.hpp"

#define ADD_METRIC(name, cfg) \
    static uint64_t name = 0; \
    registerStatsMetric("cfg", id, #name, &name); \
    name = Sim()->getCfg()->getInt(cfg);

DumpHwConfig::DumpHwConfig(uint64_t id)
{
    // dump hardware configuration
    registerStatsMetric("cfg", id, "outstanding_loads", &scalar_load_queue);
    scalar_load_queue = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_loads", id);

    registerStatsMetric("cfg", id, "outstanding_stores", &scalar_store_queue);
    scalar_store_queue = Sim()->getCfg()->getIntArray("perf_model/core/rob_timer/outstanding_stores", id);

    registerStatsMetric("cfg", id, "outstanding_vec_loads", &vec_load_queue);
    vec_load_queue = Sim()->getCfg()->getInt("perf_model/core/rob_timer/outstanding_vec_loads");

    registerStatsMetric("cfg", id, "outstanding_vec_stores", &vec_store_queue);
    vec_store_queue = Sim()->getCfg()->getInt("perf_model/core/rob_timer/outstanding_vec_stores");

    ADD_METRIC(int_prf, "perf_model/core/rob_timer/int_physical_registers");
    ADD_METRIC(fp_prf,  "perf_model/core/rob_timer/float_physical_registers");
    ADD_METRIC(vec_prf, "perf_model/core/rob_timer/vec_physical_registers");

    ADD_METRIC(vlen, "general/vlen");
    ADD_METRIC(dlen, "general/dlen");

    ADD_METRIC(vec_iq_size, "perf_model/core/interval_timer/vec_window_size");

    scalar_alu_iq_size = Sim()->getCfg()->getInt("perf_model/core/interval_timer/alu_window_size");
    scalar_lsu_iq_size = Sim()->getCfg()->getInt("perf_model/core/interval_timer/lsu_window_size");
    scalar_fpu_iq_size = Sim()->getCfg()->getInt("perf_model/core/interval_timer/fpu_window_size");
    registerStatsMetric("cfg", id, "scalar_alu_iq_size", &scalar_alu_iq_size);
    registerStatsMetric("cfg", id, "scalar_lsu_iq_size", &scalar_lsu_iq_size);
    registerStatsMetric("cfg", id, "scalar_fpu_iq_size", &scalar_fpu_iq_size);

    ADD_METRIC(rob_size, "perf_model/core/interval_timer/rob_hw_size");

    ADD_METRIC(dram_latency, "perf_model/dram/latency");

    bool use_bloom_filter = Sim()->getCfg()->getBool("perf_model/core/rob_timer/bloom_filter");
    if (use_bloom_filter) {
        // Bloom filter(2^length ビット)は 64-bit SRAM の2バンク構成で実装する想定。
        // McPAT LoadQ の実効エントリ幅 = 全ビット数 / 2バンク = 2^(length-1)。
        //   例: length=7 → 128/2 = 64 bit, length=8 → 256/2 = 128 bit。
        // (以前は 2^length をそのまま幅にしていたため、エントリ数が少ない DINO でも
        //  VLDQ 面積が BASE を上回る不当な結果になっていた。バンク分割で是正。)
        vldq_width = 1 << (Sim()->getCfg()->getInt("perf_model/core/rob_timer/bloom_filter_length") - 1);
    } else {
        vldq_width = 64;
    }
    registerStatsMetric("cfg", id, "vldq_width", &vldq_width);

    ADD_METRIC(scalar_ldq_size, "perf_model/core/rob_timer/outstanding_loads");
    ADD_METRIC(scalar_stq_size, "perf_model/core/rob_timer/outstanding_stores");
}
