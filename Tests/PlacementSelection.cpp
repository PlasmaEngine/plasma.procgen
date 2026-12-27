// Standalone regression test. Build with c++ -std=c++20 -ISource Tests/PlacementSelection.cpp
#include <ProcGenPlugin/Components/Implementation/PlacementSelection.h>

#include <array>
#include <cassert>
#include <cstdint>

using namespace plProcGenInternal;

namespace
{
  struct Shape
  {
    std::uint32_t m_uiSortingKey;
  };

  struct Prefab
  {
    bool valid;
    constexpr bool IsValid() const { return valid; }
  };

  template <typename T, unsigned N>
  struct List
  {
    std::array<T, N> items;
    constexpr unsigned GetCount() const { return N; }
    constexpr const T& operator[](unsigned i) const { return items.at(i); }
  };
}

int main()
{
  // All queue subsets, including every tie at the highest representable key.
  for (unsigned mask = 0; mask < 8; ++mask)
  {
    Shape sphere{UINT32_MAX}, box{UINT32_MAX}, image{UINT32_MAX};
    Shape* s = (mask & 1) ? &sphere : nullptr;
    Shape* b = (mask & 2) ? &box : nullptr;
    Shape* i = (mask & 4) ? &image : nullptr;
    if (s)
    {
      assert(NextVolume(s, b, i) == s);
      s = nullptr;
    }
    if (b)
    {
      assert(NextVolume(s, b, i) == b);
      b = nullptr;
    }
    if (i)
    {
      assert(NextVolume(s, b, i) == i);
      i = nullptr;
    }
    assert(NextVolume(s, b, i) == nullptr);
  }

  Shape sphere{UINT32_MAX}, box{1}, image{0};
  assert(NextVolume(&sphere, &box, &image) == &image);
  assert(NextVolume<Shape>(&sphere, &box, nullptr) == &box);
  static_assert(DivideVolume(1.0f, 0.0f) == 1.0f);
  static_assert(DivideVolume(4.0f, 2.0f) == 2.0f);

  constexpr List<Prefab, 1> one{{Prefab{true}}};
  constexpr List<Prefab, 2> two{{Prefab{true}, Prefab{true}}};
  constexpr List<Prefab, 2> invalid{{Prefab{true}, Prefab{false}}};
  constexpr List<bool, 2> accepted{{true, false}};
  static_assert(HasPrefabAt(one, 0));
  static_assert(!HasPrefabAt(one, 1));
  static_assert(!HasPrefabAt(invalid, 1));
  static_assert(!NeedsPrefabFallback(accepted, one, 1));
  static_assert(!NeedsPrefabFallback(accepted, two, 0));
  static_assert(NeedsPrefabFallback(accepted, two, 1));
  static_assert(!NeedsPrefabFallback(accepted, invalid, 1));
  static_assert(!NeedsPrefabFallback(accepted, two, UINT32_MAX));
}
