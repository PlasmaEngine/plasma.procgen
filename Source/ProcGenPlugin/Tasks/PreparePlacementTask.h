#pragma once

#include <Foundation/Strings/String.h>
#include <ProcGenPlugin/Declarations.h>

namespace plProcGenInternal
{
  class PreparePlacementTask final
  {
  public:
    PreparePlacementTask(PlacementData* pData, const char* szName);
    ~PreparePlacementTask();

    void Clear() {}
    void Execute();

    const char* GetName() const { return m_sName.GetData(); }

  private:
    friend class PlacementTile;

    plString m_sName;
    PlacementData* m_pData = nullptr;
  };
} // namespace plProcGenInternal
