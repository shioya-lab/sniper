#ifndef __STREAM_PREFETCHER_H
#define __STREAM_PREFETCHER_H

#include "core.h"
#include "prefetcher.h"

class StreamPrefetcher : public Prefetcher
{
    public:
        StreamPrefetcher(String configName, core_id_t core_id, UInt32 shared_cores);
        virtual std::vector<IntPtr> getNextAddress(IntPtr current_address, Core::mem_op_t mem_op_type, IntPtr pc, uint64_t uop_idx, core_id_t core_id);

    private:
        // Initializing phase
        enum InitPhase
        {
            // After constructing and before object connection.
            // ParamExchange::LoadParam() must be called in this phase or later.
            INIT_PRE_CONNECTION,
            // After connection
            INIT_POST_CONNECTION
        };

        enum StreamStatus
        {
            SS_INVALID,
            SS_TRAINING,    // Including 'Allocated' state as 'trainingCount' == 0.
            SS_MONITOR
        };

        struct Stream
        {
            StreamStatus status;    // Stream status

            IntPtr orig;      // An first accessed address of a stream
            IntPtr addr;      // A current 'start' address of a stream
            IntPtr MonitorWindow;   // An effective distance is calculated
                                    // by a 'distance' parameter and a line size.
            IntPtr TrainingWindow;  //


            int  count;     // Access count
            bool ascending; // Stream direction

            size_t hist_id;

            Stream() {
                Reset();
            }

            void Reset()
            {
                status = SS_INVALID;
                ascending = true;
                count = 0;
                hist_id = 0;
            }

            String ToString() const;
        };


        const core_id_t core_id;
        const UInt32    shared_cores;
        const String    configName;

        size_t m_hist_id;

        InitPhase phase;
        typedef std::vector< Stream *> StreamTable;

        StreamTable m_stream_table;

        int m_cache_block_size;
        int m_monitor_window_size;
        int m_degree;
        size_t m_stream_table_size;
        int m_training_window_size;
        int m_training_threshold;
        int m_prefetch_distance;   // NextLine フォールバックの先読み距離(ライン数)。
                                   // DRAM レイテンシを隠すため十分先(既定16)から prefetch する。

        UInt64 m_effectiveMonitorWindow;
        UInt64 m_effectiveTrainingWindow;

        UInt64 m_log_current_pc; // MYLOGでの表示用

        const bool m_enable_log;
        const UInt64 m_pref_target_log;

        bool is_in_window( IntPtr addr, IntPtr start, IntPtr windowSize, bool ascending );

        IntPtr MaskLineOffset (IntPtr addr);

        typedef uint32_t CacheAccess;

        std::pair<bool, size_t> UpdateMonitorStream (const IntPtr address);
        bool UpdateTrainingStream(const IntPtr address);
        void AllocateStream(const IntPtr address, Core::mem_op_t mem_op_type);

   bool isInEntryRegion (IntPtr current_address);
};

#endif // __STREAM_PREFETCHER_H
