#ifndef SHADOW_MEMORY_H
#define SHADOW_MEMORY_H

#include "fixed_types.h"
#include "subsecond_time.h"

#include <unordered_map>
#include <unordered_set>

// Memory contents recovered from the SIFT trace's recorded load values.
//
// The DMP prefetcher needs the *contents* of an index array line at the moment
// its prefetch completes, which is earlier than the point where the trace shows
// those elements being loaded. A single pre-pass over the trace file collects
// every recorded load value, so the contents are available whenever the timing
// model asks for them.
//
// Locations whose contents are not constant over the traced region are refused:
// an address that shows two different values, or that appears as a memory
// operand without a value (a store, for instance), is marked unstable and
// lookup() fails for it. Index arrays in the graph kernels are read-only during
// the region of interest, so they stay stable; anything the program writes is
// simply invisible to the prefetcher instead of being reported wrongly.
class ShadowMemory
{
   public:
      // Single instance, created on first use
      static ShadowMemory* getInstance();

      // Reads the whole trace once and records load values. Repeated calls with
      // the same file do nothing.
      void prescanTrace(const String &filename);

      // Contents at address, or false when unknown/unstable/size mismatch
      bool lookup(IntPtr address, UInt8 size, UInt64 &value) const;

      // Contents at address whatever the recorded access size was
      bool lookup(IntPtr address, UInt64 &value, UInt8 &size) const;

      UInt64 getNumStable() const { return m_num_stable; }
      UInt64 getNumUnstable() const { return m_num_unstable; }
      bool isPopulated() const { return !m_values.empty(); }

   private:
      ShadowMemory() : m_num_stable(0), m_num_unstable(0) {}

      struct Entry
      {
         UInt64 value;
         UInt8 size;
         bool stable;
      };

      void record(IntPtr address, UInt8 size, UInt64 value);
      void markUnstable(IntPtr address);

      std::unordered_map<IntPtr, Entry> m_values;
      std::unordered_set<std::string> m_scanned;
      UInt64 m_num_stable;
      UInt64 m_num_unstable;
};

#endif // SHADOW_MEMORY_H
