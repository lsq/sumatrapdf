/* Copyright 2022 the SumatraPDF project authors (see AUTHORS file).
   License: Simplified BSD (see COPYING.BSD) */

namespace dict {

struct MapSlot;

// value returned by dereferencing StrToInt::Iterator
struct StrIntEntry {
    Str key;
    int val;
};

// the initial capacity (in entries) when none is given; the table grows as needed
constexpr int kDictDefaultInitialSize = 64;

// a dictionary whose keys are strings and the values are integers
class StrToInt {
  public:
    explicit StrToInt(int initialSize = kDictDefaultInitialSize);
    ~StrToInt();
    StrToInt(const StrToInt&) = delete;
    StrToInt& operator=(const StrToInt&) = delete;

    int Count() const;

    bool Insert(Str key, int val, int* existingValOut = nullptr);

    bool Remove(Str key, int* removedValOut);
    bool Get(Str key, int* valOut) const;

    // --- iteration support (adapted to the upstream MapSlot layout) ---
    class Iterator {
      public:
        Iterator() = default; // sentinel / end()
        StrIntEntry operator*() const; // implemented in Dict.cpp (needs MapSlot layout)
        Iterator& operator++();        // implemented in Dict.cpp

        bool operator!=(const Iterator& other) const { return slotIdx != other.slotIdx; }
        bool operator==(const Iterator& other) const { return slotIdx == other.slotIdx; }

      private:
        friend class StrToInt;
        Iterator(const StrToInt* d, int idx) : dict(d), slotIdx(idx) {}
        // advances idx to the next occupied slot, or d->nSlots for end
        static int NextOccupied(const StrToInt* d, int idx);
        const StrToInt* dict = nullptr;
        int slotIdx = -1; // -1 == end()
    };

    Iterator begin() const;
    Iterator end() const { return Iterator(); }

  private:
    MapSlot* slots = nullptr;
    int nSlots = 0; // a power of 2, 0 until the first Insert()
    int nUsed = 0;
    int firstSlots = 0;
    // the keys, back to back: a varint length, then the bytes
    char* keys = nullptr;
    u32 keysLen = 0;
    u32 keysCap = 0;

    int Find(Str key, u32 hash) const;
    bool KeyEq(u32 keyOff, Str key) const;
    u32 AppendKey(Str key);
    bool Grow();
};

} // namespace dict
