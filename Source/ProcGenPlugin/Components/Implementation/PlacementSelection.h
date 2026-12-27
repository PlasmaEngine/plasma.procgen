#pragma once

namespace plProcGenInternal
{
  // No key is reserved. Equal keys keep sphere, box, image priority.
  template <typename Shape>
  constexpr Shape* NextVolume(Shape* pSphere, Shape* pBox, Shape* pImage)
  {
    Shape* pNext = pSphere;
    if (pBox && (!pNext || pBox->m_uiSortingKey < pNext->m_uiSortingKey))
      pNext = pBox;
    if (pImage && (!pNext || pImage->m_uiSortingKey < pNext->m_uiSortingKey))
      pNext = pImage;
    return pNext;
  }

  // A vegetation type can have a fallback only at the same index in Objects.
  template <typename Prefabs>
  constexpr bool HasPrefabAt(const Prefabs& prefabs, unsigned int index)
  {
    return index < prefabs.GetCount() && prefabs[index].IsValid();
  }

  template <typename AcceptedTypes, typename Prefabs>
  constexpr bool NeedsPrefabFallback(const AcceptedTypes& accepted, const Prefabs& prefabs, unsigned int index)
  {
    return index < accepted.GetCount() && !accepted[index] && HasPrefabAt(prefabs, index);
  }

  constexpr float DivideVolume(float initial, float divisor)
  {
    return divisor == 0.0f ? initial : initial / divisor;
  }
} // namespace plProcGenInternal
