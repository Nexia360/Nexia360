/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/cpu/entry_table.h"

#include "xenia/base/profiling.h"
#include "xenia/base/threading.h"

namespace xe {
namespace cpu {

EntryTable::EntryTable() = default;

EntryTable::~EntryTable() {
  auto global_lock = global_critical_region_.Acquire();
  for (auto it : map_.Values()) {
    Entry* entry = it;
    delete entry;
  }
  for (Entry* entry : retired_) {
    delete entry;
  }
}

Entry* EntryTable::Get(uint32_t address) {
  auto global_lock = global_critical_region_.Acquire();
  uint32_t idx = map_.IndexForKey(address);
  if (idx == map_.size() || *map_.KeyAt(idx) != address) {
    return nullptr;
  }
  Entry* entry = *map_.ValueAt(idx);
  if (entry) {
    // TODO(benvanik): wait if needed?
    if (entry->status != Entry::STATUS_READY) {
      entry = nullptr;
    }
  }
  return entry;
}

Entry::Status EntryTable::GetOrCreate(uint32_t address, Entry** out_entry) {
  // TODO(benvanik): replace with a map with wait-free for find.
  // https://github.com/facebook/folly/blob/master/folly/AtomicHashMap.h

  auto global_lock = global_critical_region_.Acquire();

  uint32_t idx = map_.IndexForKey(address);

  Entry* entry = idx != map_.size() && *map_.KeyAt(idx) == address
                     ? *map_.ValueAt(idx)
                     : nullptr;
  Entry::Status status;
  if (entry) {
    // If we aren't ready yet spin and wait.
    if (entry->status == Entry::STATUS_COMPILING) {
      // chrispy: i think this is dead code, if we are compiling we're holding
      // the global lock, arent we? so we wouldnt be executing here
      // Still compiling, so spin.
      do {
        global_lock.unlock();
        // TODO(benvanik): sleep for less time?
        xe::threading::Sleep(std::chrono::microseconds(10));
        global_lock.lock();
      } while (entry->status == Entry::STATUS_COMPILING);
    }
    status = entry->status;
  } else {
    // Create and return for initialization.
    entry = new Entry();
    entry->address = address;
    entry->end_address = 0;
    entry->status = Entry::STATUS_COMPILING;
    entry->function = 0;
    map_.InsertAt(address, entry, idx);
    // map_[address] = entry;
    status = Entry::STATUS_NEW;
  }
  global_lock.unlock();
  *out_entry = entry;
  return status;
}

void EntryTable::MarkReady(Entry* entry, Function* function,
                           uint32_t end_address) {
  auto global_lock = global_critical_region_.Acquire();
  entry->function = function;
  entry->end_address = end_address;
  entry->status = Entry::STATUS_READY;
}

void EntryTable::MarkFailed(Entry* entry) {
  auto global_lock = global_critical_region_.Acquire();
  entry->status = Entry::STATUS_FAILED;
}

void EntryTable::Delete(uint32_t address) {
  auto global_lock = global_critical_region_.Acquire();
  uint32_t idx = map_.IndexForKey(address);
  if (idx != map_.size() && *map_.KeyAt(idx) == address) {
    retired_.push_back(*map_.ValueAt(idx));
    map_.EraseAt(idx);
  }
}

void EntryTable::Clear() {
  auto global_lock = global_critical_region_.Acquire();
  for (Entry* entry : map_.Values()) {
    delete entry;
  }
  map_.clear();
  for (Entry* entry : retired_) {
    delete entry;
  }
  retired_.clear();
}

std::vector<Function*> EntryTable::DeleteRange(uint32_t start, uint32_t end) {
  auto global_lock = global_critical_region_.Acquire();
  std::vector<Function*> removed;
  // The map is sorted by start address, but a function starting anywhere
  // below the range can reach into it, so every entry up to its end is
  // checked.
  const uint32_t last =
      end == UINT32_MAX ? map_.size() : map_.IndexForKey(end + 1);
  for (uint32_t i = last; i-- > 0;) {
    Entry* entry = *map_.ValueAt(i);
    if (entry->status != Entry::STATUS_READY || entry->end_address < start) {
      continue;
    }
    // Left allocated, like Delete does: code that is already running holds
    // pointers into it and only the next lookup needs to miss.
    removed.push_back(entry->function);
    retired_.push_back(entry);
    map_.EraseAt(i);
  }
  return removed;
}

std::vector<uint32_t> EntryTable::DeleteFailedRange(uint32_t start,
                                                    uint32_t end) {
  auto global_lock = global_critical_region_.Acquire();
  std::vector<uint32_t> removed;
  const uint32_t last =
      end == UINT32_MAX ? map_.size() : map_.IndexForKey(end + 1);
  for (uint32_t i = last; i-- > 0;) {
    Entry* entry = *map_.ValueAt(i);
    if (entry->address < start) {
      break;
    }
    if (entry->status != Entry::STATUS_FAILED) {
      continue;
    }
    removed.push_back(entry->address);
    retired_.push_back(entry);
    map_.EraseAt(i);
  }
  return removed;
}

std::vector<Function*> EntryTable::FindWithAddress(uint32_t address) {
  auto global_lock = global_critical_region_.Acquire();
  std::vector<Function*> fns;
  for (auto& it : map_.Values()) {
    Entry* entry = it;
    if (address >= entry->address && address <= entry->end_address) {
      if (entry->status == Entry::STATUS_READY) {
        fns.push_back(entry->function);
      }
    }
  }
  return fns;
}
}  // namespace cpu
}  // namespace xe
