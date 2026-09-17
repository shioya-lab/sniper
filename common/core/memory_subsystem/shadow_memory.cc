#include "shadow_memory.h"
#include "log.h"
#include "sift_reader.h"

#include <cstdio>

ShadowMemory* ShadowMemory::getInstance()
{
   static ShadowMemory instance;
   return &instance;
}

void ShadowMemory::record(IntPtr address, UInt8 size, UInt64 value)
{
   auto it = m_values.find(address);
   if (it == m_values.end())
   {
      m_values[address] = Entry{value, size, true};
      m_num_stable++;
      return;
   }

   if (!it->second.stable)
      return;

   if (it->second.size != size || it->second.value != value)
   {
      it->second.stable = false;
      m_num_stable--;
      m_num_unstable++;
   }
}

void ShadowMemory::markUnstable(IntPtr address)
{
   auto it = m_values.find(address);
   if (it == m_values.end())
   {
      m_values[address] = Entry{0, 0, false};
      m_num_unstable++;
      return;
   }

   if (it->second.stable)
   {
      it->second.stable = false;
      m_num_stable--;
      m_num_unstable++;
   }
}

void ShadowMemory::prescanTrace(const String &filename)
{
   std::string name(filename.c_str());
   if (m_scanned.count(name))
      return;
   m_scanned.insert(name);

   Sift::Reader reader(filename.c_str());
   Sift::Instruction inst;
   UInt64 icount = 0, values = 0;

   while (reader.Read(inst))
   {
      icount++;

      // A trace recorded without values would otherwise fill the map with
      // millions of "unstable" entries for no benefit: give up early.
      if (icount == 1000000 && values == 0)
      {
         m_values.clear();
         m_num_stable = 0;
         m_num_unstable = 0;
         printf("[SHADOWMEM] %s: no load values in the first %" PRId64 " instructions, skipping"
                " (regenerate the trace with SNIPER_SIFT_MEM_VALUES=1 to enable DMP)\n",
                name.c_str(), icount);
         fflush(stdout);
         return;
      }
      for (int i = 0; i < inst.num_addresses; ++i)
      {
         if (inst.value_size[i])
         {
            record(inst.addresses[i], inst.value_size[i], inst.values[i]);
            values++;
         }
         else
         {
            // Operand without a value: a store, or a trace recorded without
            // value support. Either way the contents cannot be trusted.
            markUnstable(inst.addresses[i]);
         }
      }
   }

   printf("[SHADOWMEM] %s: %" PRId64 " instructions, %" PRId64 " values, %" PRId64 " stable / %" PRId64 " unstable addresses\n",
          name.c_str(), icount, values, m_num_stable, m_num_unstable);
   if (values == 0)
      printf("[SHADOWMEM] warning: trace carries no load values (regenerate it with SNIPER_SIFT_MEM_VALUES=1)\n");
   fflush(stdout);
}

bool ShadowMemory::lookup(IntPtr address, UInt8 size, UInt64 &value) const
{
   auto it = m_values.find(address);
   if (it == m_values.end() || !it->second.stable || it->second.size != size)
      return false;

   value = it->second.value;
   return true;
}

bool ShadowMemory::lookup(IntPtr address, UInt64 &value, UInt8 &size) const
{
   auto it = m_values.find(address);
   if (it == m_values.end() || !it->second.stable)
      return false;

   value = it->second.value;
   size = it->second.size;
   return true;
}
