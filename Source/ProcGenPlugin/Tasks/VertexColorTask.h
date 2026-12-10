#pragma once

#include <Foundation/CodeUtils/Expression/ExpressionVM.h>
#include <Foundation/Strings/String.h>
#include <ProcGenPlugin/Declarations.h>

struct plMeshBufferResourceDescriptor;
class plVolumeCollection;

namespace plProcGenInternal
{
  class VertexColorTask final
  {
  public:
    VertexColorTask();
    ~VertexColorTask();

    void SetName(plStringView sName) { m_sName = sName; }
    const char* GetName() const { return m_sName.GetData(); }

    void Prepare(const plWorld& world, const plMeshBufferResourceDescriptor& desc, const plTransform& transform, const plBoundingBox& bbox, plArrayPtr<plSharedPtr<const VertexColorOutput>> outputs, plArrayPtr<plProcVertexColorMapping> outputMappings, plArrayPtr<plColorLinearUB> outputVertexColors);
    void Execute();

  private:
    plString m_sName;
    plHybridArray<plSharedPtr<const VertexColorOutput>, 2> m_Outputs;
    plHybridArray<plProcVertexColorMapping, 2> m_OutputMappings;

    struct InputVertex
    {
      PL_DECLARE_POD_TYPE();

      plVec3 m_vPosition;
      plVec3 m_vNormal;
      plColor m_Color;
      plUInt32 m_uiIndex;
    };

    plDynamicArray<InputVertex> m_InputVertices;

    plDynamicArray<plColor> m_TempData;
    plArrayPtr<plColorLinearUB> m_OutputVertexColors;

    plDeque<plVolumeCollection> m_VolumeCollections;
    plExpression::GlobalData m_GlobalData;

    plExpressionVM m_VM;
  };
} // namespace plProcGenInternal
