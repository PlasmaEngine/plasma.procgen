#include <ProcGenPlugin/ProcGenPluginPCH.h>

#include <Core/Interfaces/PhysicsWorldModule.h>
#include <Core/Messages/UpdateLocalBoundsMessage.h>
#include <Core/Prefabs/PrefabResource.h>
#include <Core/World/World.h>
#include <Core/WorldSerializer/WorldReader.h>
#include <Core/WorldSerializer/WorldWriter.h>
#include <Foundation/Configuration/CVar.h>
#include <Foundation/Profiling/Profiling.h>
#include <Foundation/Utilities/Stats.h>
#include <ProcGenPlugin/Components/Implementation/PlacementTile.h>
#include <ProcGenPlugin/Components/ProcPlacementComponent.h>
#include <ProcGenPlugin/Tasks/FindPlacementTilesTask.h>
#include <ProcGenPlugin/Tasks/PlacementData.h>
#include <ProcGenPlugin/Tasks/PlacementTask.h>
#include <ProcGenPlugin/Tasks/PreparePlacementTask.h>
#include <RendererCore/Debug/DebugRenderer.h>
#include <RendererCore/Material/MaterialResource.h>
#include <RendererCore/Meshes/MeshComponentBase.h>
#include <RendererCore/Pipeline/ExtractedRenderData.h>
#include <RendererCore/Pipeline/View.h>
#include <RendererCore/RenderWorld/RenderWorld.h>
#include <RendererFoundation/Device/Device.h>

using namespace plProcGenInternal;

plCVarInt cvar_ProcGenProcessingMaxTiles("ProcGen.Processing.MaxTiles", 8, plCVarFlags::Default, "Maximum number of tiles in process");
plCVarInt cvar_ProcGenProcessingMaxNewObjectsPerFrame("ProcGen.Processing.MaxNewObjectsPerFrame", 256, plCVarFlags::Default, "Soft placement budget per frame. Complete tiles and multi-root prefabs can exceed it.");
plCVarBool cvar_ProcGenVisTiles("ProcGen.VisTiles", false, plCVarFlags::Default, "Enables debug visualization of procedural placement tiles");
plCVarBool cvar_ProcGenVegetationGpuInstancing("ProcGen.Vegetation.GpuInstancing", true, plCVarFlags::Default, "Enables render-only GPU instancing for compatible procedural placement prefabs");

namespace
{
  struct CachedFlattenedPrefab
  {
    bool m_bValid = false;
    FlattenedPrefabRenderData m_RenderData;
  };

  plMutex s_FlattenedPrefabMutex;
  plUInt64 s_uiPrefabGeneration = 0;
  plHashTable<plString, CachedFlattenedPrefab> s_FlattenedPrefabCache;
  plHashSet<plUInt64> s_ChangedRenderResources;

  // Hold s_FlattenedPrefabMutex. Batch invalidations so a transition unloading
  // many meshes does not scan the cache per resource and per listening world.
  void InvalidateRenderResources()
  {
    if (s_ChangedRenderResources.IsEmpty())
      return;
    for (auto it = s_FlattenedPrefabCache.GetIterator(); it.IsValid();)
    {
      bool bRemove = !it.Value().m_bValid;
      for (const auto& entry : it.Value().m_RenderData.m_Entries)
      {
        if (s_ChangedRenderResources.Contains(entry.m_hMesh.GetResourceIDHash()) ||
            s_ChangedRenderResources.Contains(entry.m_hMaterial.GetResourceIDHash()))
        {
          bRemove = true;
          break;
        }
      }
      if (bRemove)
        it = s_FlattenedPrefabCache.Remove(it);
      else
        it.Next();
    }
    s_ChangedRenderResources.Clear();
  }

  bool IsAcceleratedVegetationCategory(plRenderData::Category category)
  {
    return category == plDefaultRenderDataCategories::LitOpaque ||
           category == plDefaultRenderDataCategories::LitOpaqueStatic ||
           category == plDefaultRenderDataCategories::LitOpaqueDynamic ||
           category == plDefaultRenderDataCategories::LitMasked ||
           category == plDefaultRenderDataCategories::LitMaskedStatic ||
           category == plDefaultRenderDataCategories::LitMaskedDynamic ||
           category == plDefaultRenderDataCategories::LitForwardOpaque ||
           category == plDefaultRenderDataCategories::LitForwardOpaqueStatic ||
           category == plDefaultRenderDataCategories::LitForwardOpaqueDynamic ||
           category == plDefaultRenderDataCategories::SimpleOpaque;
  }

  void CollectObjects(plGameObject* pObject, plDynamicArray<plGameObject*>& ref_objects)
  {
    ref_objects.PushBack(pObject);

    for (auto it = pObject->GetChildren(); it.IsValid(); ++it)
    {
      CollectObjects(it, ref_objects);
    }
  }

  CachedFlattenedPrefab GetFlattenedPrefabData(const plPrefabResourceHandle& hPrefab)
  {
    if (!hPrefab.IsValid())
      return {};

    const plString sResourceId = hPrefab.GetResourceID();
    plUInt64 uiGeneration;
    {
      PL_LOCK(s_FlattenedPrefabMutex);
      InvalidateRenderResources();
      if (const auto* pCached = s_FlattenedPrefabCache.GetValue(sResourceId))
        return *pCached;
      uiGeneration = s_uiPrefabGeneration;
    }

    // Resource loading and world creation can themselves trigger resource events.
    // Never return a reference into a table that another world can clear.
    CachedFlattenedPrefab result;
    auto CacheAndReturn = [&]() -> CachedFlattenedPrefab {
      PL_LOCK(s_FlattenedPrefabMutex);
      if (uiGeneration != s_uiPrefabGeneration)
      {
        result.m_bValid = false;
        result.m_RenderData.m_sFallbackReason = "resource changed during prefab probe";
      }
      else
      {
        s_FlattenedPrefabCache.Insert(sResourceId, result);
      }
      return std::move(result);
    };

    plResourceLock<plPrefabResource> pPrefab(hPrefab, plResourceAcquireMode::BlockTillLoaded_NeverFail);
    if (pPrefab.GetAcquireResult() != plResourceAcquireResult::Final)
    {
      result.m_RenderData.m_sFallbackReason = "prefab not loaded";
      return result;
    }

    plWorldDesc worldDesc("ProcGenVegetationPrefabProbe");
    plUniquePtr<plWorld> pProbeWorld = PL_DEFAULT_NEW(plWorld, worldDesc);

    plHybridArray<plGameObject*, 8> rootObjects;
    plHybridArray<plGameObject*, 16> childObjects;

    plPrefabInstantiationOptions options;
    options.m_pCreatedRootObjectsOut = &rootObjects;
    options.m_pCreatedChildObjectsOut = &childObjects;

    pPrefab->InstantiatePrefab(*pProbeWorld, plTransform::MakeIdentity(), options);

    plDynamicArray<plGameObject*> allObjects;
    for (plGameObject* pRootObject : rootObjects)
    {
      CollectObjects(pRootObject, allObjects);
    }

    for (plGameObject* pObject : allObjects)
    {
      for (plComponent* pComponent : pObject->GetComponents())
      {
        if (!pComponent->IsActive())
          continue;

        const plMeshComponentBase* pMeshComponent = plDynamicCast<const plMeshComponentBase*>(pComponent);
        if (pMeshComponent == nullptr)
        {
          plStringBuilder sReason;
          sReason.SetFormat("unsupported active component '{}'", pComponent->GetDynamicRTTI()->GetTypeName());
          result.m_RenderData.m_sFallbackReason = sReason;
          return CacheAndReturn();
        }

        if (!pMeshComponent->GetMesh().IsValid())
        {
          result.m_RenderData.m_sFallbackReason = "mesh component without mesh";
          return CacheAndReturn();
        }

        plResourceLock<plMeshResource> pMesh(pMeshComponent->GetMesh(), plResourceAcquireMode::AllowLoadingFallback);
        if (pMesh.GetAcquireResult() != plResourceAcquireResult::Final)
        {
          result.m_RenderData.m_sFallbackReason = "mesh not loaded";
          return result;
        }
        const auto& subMeshes = pMesh->GetSubMeshes();
        const auto& meshMaterials = pMesh->GetMaterials();

        for (plUInt32 uiSubMeshIndex = 0; uiSubMeshIndex < subMeshes.GetCount(); ++uiSubMeshIndex)
        {
          const auto& subMesh = subMeshes[uiSubMeshIndex];
          const plUInt32 uiMaterialIndex = subMesh.m_uiMaterialIndex;

          plMaterialResourceHandle hMaterial = pMeshComponent->GetMaterial(uiMaterialIndex);
          if (!hMaterial.IsValid() && uiMaterialIndex < meshMaterials.GetCount())
          {
            hMaterial = meshMaterials[uiMaterialIndex];
          }

          if (!hMaterial.IsValid())
          {
            result.m_RenderData.m_sFallbackReason = "submesh without material";
            return CacheAndReturn();
          }

          bool bLoadingFallback = false;
          const plRenderData::Category category = plMaterialResource::GetRenderDataCategory(hMaterial, &bLoadingFallback);
          if (bLoadingFallback)
          {
            result.m_RenderData.m_sFallbackReason = "material not loaded";
            return result;
          }
          if (!IsAcceleratedVegetationCategory(category))
          {
            plStringBuilder sReason;
            sReason.SetFormat("unsupported material render category '{}'", plRenderData::GetCategoryName(category));
            result.m_RenderData.m_sFallbackReason = sReason;
            return CacheAndReturn();
          }

          auto& entry = result.m_RenderData.m_Entries.ExpandAndGetRef();
          entry.m_LocalTransform = pObject->GetGlobalTransform();
          entry.m_hMesh = pMeshComponent->GetMesh();
          entry.m_hMaterial = hMaterial;
          entry.m_uiMaterialSlotIndex = uiMaterialIndex;
          entry.m_uiSubMeshIndex = uiSubMeshIndex;
          entry.m_Color = pMeshComponent->GetColor();
          entry.m_vCustomData = pMeshComponent->GetCustomData();
          entry.m_fBoundingSphereRadius = pMesh->GetBounds().m_fSphereRadius;
        }
      }
    }

    if (result.m_RenderData.m_Entries.IsEmpty())
    {
      result.m_RenderData.m_sFallbackReason = "prefab contains no mesh render entries";
    }
    else
    {
      result.m_bValid = true;
    }

    return CacheAndReturn();
  }
} // namespace

plProcPlacementComponentManager::plProcPlacementComponentManager(plWorld* pWorld)
  : plComponentManager<plProcPlacementComponent>(pWorld)
{
}

plProcPlacementComponentManager::~plProcPlacementComponentManager() = default;

void plProcPlacementComponentManager::Initialize()
{
  SUPER::Initialize();

  {
    auto desc = PL_CREATE_MODULE_UPDATE_FUNCTION_DESC(plProcPlacementComponentManager::FindTiles, this);
    desc.m_Phase = plWorldModule::UpdateFunctionDesc::Phase::PreAsync;
    desc.m_fPriority = 10000.0f;

    this->RegisterUpdateFunction(desc);
  }

  {
    auto desc = PL_CREATE_MODULE_UPDATE_FUNCTION_DESC(plProcPlacementComponentManager::PreparePlace, this);
    desc.m_Phase = plWorldModule::UpdateFunctionDesc::Phase::Async;

    this->RegisterUpdateFunction(desc);
  }

  {
    auto desc = PL_CREATE_MODULE_UPDATE_FUNCTION_DESC(plProcPlacementComponentManager::PlaceObjects, this);
    desc.m_Phase = plWorldModule::UpdateFunctionDesc::Phase::PostAsync;

    this->RegisterUpdateFunction(desc);
  }

  plResourceManager::GetResourceEvents().AddEventHandler(plMakeDelegate(&plProcPlacementComponentManager::OnResourceEvent, this));
}

void plProcPlacementComponentManager::Deinitialize()
{
  plResourceManager::GetResourceEvents().RemoveEventHandler(plMakeDelegate(&plProcPlacementComponentManager::OnResourceEvent, this));

  Plasma::JobSystem::WaitForCounter(&m_UpdateTilesCounter, 0, Plasma::JobLane::Worker);
  for (auto& task : m_ProcessingTasks)
  {
    if (task.IsScheduled())
    {
      task.m_PlacementJobHandle.Wait();
    }
  }

  for (auto& activeTile : m_ActiveTiles)
  {
    activeTile.Deinitialize(*GetWorld());
  }
  m_ActiveTiles.Clear();

  SUPER::Deinitialize();
}

void plProcPlacementComponentManager::FindTiles(const plWorldModule::UpdateContext& context)
{
  // Resource events may originate on worker threads. Only the world update
  // is allowed to inspect component contexts and retire their tiles.
  plHashSet<plUInt64> changed;
  {
    PL_LOCK(m_ReloadMutex);
    changed.Swap(m_ReloadedResources);
  }
  if (!changed.IsEmpty())
  {
    {
      PL_LOCK(s_FlattenedPrefabMutex);
      InvalidateRenderResources();
    }
    for (auto it = GetComponents(); it.IsValid(); it.Next())
    {
      if (!it->IsActive() || !it->m_hResource.IsValid())
        continue;

      bool bReload = changed.Contains(it->m_hResource.GetResourceIDHash());
      for (const auto& output : it->m_OutputContexts)
      {
        if (bReload || output.m_pOutput == nullptr)
          continue;
        for (const auto& hPrefab : output.m_pOutput->m_ObjectsToPlace)
        {
          if (hPrefab.IsValid() && changed.Contains(hPrefab.GetResourceIDHash()))
          {
            bReload = true;
            break;
          }
        }
      }
      if (bReload && !m_ComponentsToUpdate.Contains(it->GetHandle()))
        m_ComponentsToUpdate.PushBack(it->GetHandle());
    }

    for (const auto& tile : m_ActiveTiles)
    {
      if (tile.IsValid() && tile.UsesRenderResource(changed) && !m_ComponentsToUpdate.Contains(tile.GetDesc().m_hComponent))
        m_ComponentsToUpdate.PushBack(tile.GetDesc().m_hComponent);
    }
  }

  bool bAnyObjectsRemoved = false;

  for (auto& hComponent : m_ComponentsToUpdate)
  {
    plProcPlacementComponent* pComponent = nullptr;
    if (!TryGetComponent(hComponent, pComponent))
    {
      continue;
    }

    RemoveTilesForComponent(pComponent, &bAnyObjectsRemoved);

    plResourceLock<plProcGenGraphResource> pResource(pComponent->m_hResource, plResourceAcquireMode::BlockTillLoaded);
    auto outputs = pResource->GetPlacementOutputs();

    pComponent->m_OutputContexts.Clear();
    pComponent->m_OutputContexts.SetCount(outputs.GetCount());
    for (plUInt32 uiIndex = 0; uiIndex < outputs.GetCount(); ++uiIndex)
    {
      const auto& pOutput = outputs[uiIndex];
      if (pOutput->IsValid())
      {
        auto& outputContext = pComponent->m_OutputContexts[uiIndex];
        outputContext.m_pOutput = pOutput;
        outputContext.m_pUpdateTilesTask = PL_DEFAULT_NEW(FindPlacementTilesTask, pComponent, uiIndex);
      }
    }
  }
  m_ComponentsToUpdate.Clear();

  // If we removed any objects during resource update do nothing else this frame so objects are actually deleted before we place new ones.
  if (bAnyObjectsRemoved)
  {
    return;
  }

  // Schedule find tiles tasks
  Plasma::JobSystem::WaitForCounter(&m_UpdateTilesCounter, 0, Plasma::JobLane::Worker);

  plHybridArray<FindPlacementTilesTask*, 32> tasksToRun;
  for (auto& visibleComponent : m_VisibleComponents)
  {
    plProcPlacementComponent* pComponent = nullptr;
    if (!TryGetComponent(visibleComponent.m_hComponent, pComponent))
    {
      continue;
    }

    auto& outputContexts = pComponent->m_OutputContexts;
    for (auto& outputContext : outputContexts)
    {
      if (outputContext.m_pUpdateTilesTask == nullptr)
        continue;

      if (!outputContext.m_pUpdateTilesTask->HasCameraPositions())
      {
        tasksToRun.PushBack(outputContext.m_pUpdateTilesTask.Borrow());
      }

      outputContext.m_pUpdateTilesTask->AddCameraPosition(visibleComponent.m_vCameraPosition);
    }
  }

  if (!tasksToRun.IsEmpty())
  {
    m_UpdateTilesCounter.Reset(static_cast<plInt32>(tasksToRun.GetCount()));
    plHybridArray<Plasma::Job*, 32> jobs;
    jobs.SetCountUninitialized(tasksToRun.GetCount());

    for (plUInt32 i = 0; i < tasksToRun.GetCount(); ++i)
    {
      Plasma::Job* pJob = Plasma::JobSystem::AllocateJob();
      pJob->fn = [](Plasma::Job& job, plUInt32 /*uiWorkerIndex*/)
      {
        FindPlacementTilesTask* pTask = job.PayloadAs<FindPlacementTilesTask*>();
        Plasma::JobSystem::ScopedJobExecution scope(pTask->GetName(), /*bAllowWait=*/false);
        pTask->Execute();
      };
      pJob->counter = &m_UpdateTilesCounter;
      pJob->lane = static_cast<plUInt16>(Plasma::JobLane::Worker);
      pJob->flags = Plasma::JobFlags::Leaf | Plasma::JobFlags::HighPriority;
      pJob->PayloadAs<FindPlacementTilesTask*>() = tasksToRun[i];
      jobs[i] = pJob;
    }

    Plasma::JobSystem::SubmitBatch(jobs.GetData(), jobs.GetCount());
  }
}

void plProcPlacementComponentManager::PreparePlace(const plWorldModule::UpdateContext& context)
{
  // Find new active tiles and remove old ones
  {
    PL_PROFILE_SCOPE("Add new/remove old tiles");

    Plasma::JobSystem::WaitForCounter(&m_UpdateTilesCounter, 0, Plasma::JobLane::Worker);

    for (auto& visibleComponent : m_VisibleComponents)
    {
      plProcPlacementComponent* pComponent = nullptr;
      if (!TryGetComponent(visibleComponent.m_hComponent, pComponent))
      {
        continue;
      }

      auto& outputContexts = pComponent->m_OutputContexts;
      for (auto& outputContext : outputContexts)
      {
        auto oldTiles = outputContext.m_pUpdateTilesTask->GetOldTiles();
        for (plUInt64 uiOldTileKey : oldTiles)
        {
          plProcPlacementComponent::OutputContext::TileIndexAndAge tileIndex;
          if (outputContext.m_TileIndices.Remove(uiOldTileKey, &tileIndex))
          {
            if (tileIndex.m_uiIndex != NewTileIndex)
            {
              DeallocateTile(tileIndex.m_uiIndex);
            }
          }

          // Also remove from new tiles list
          for (plUInt32 i = 0; i < m_NewTiles.GetCount(); ++i)
          {
            auto& newTile = m_NewTiles[i];
            plUInt64 uiTileKey = GetTileKey(newTile.m_iPosX, newTile.m_iPosY);
            if (uiTileKey == uiOldTileKey)
            {
              m_NewTiles.RemoveAtAndSwap(i);
              break;
            }
          }
        }

        m_NewTiles.PushBackRange(outputContext.m_pUpdateTilesTask->GetNewTiles());
      }
    }

    // Sort new tiles
    {
      PL_PROFILE_SCOPE("Sort new tiles");

      // Update distance to camera
      for (auto& newTile : m_NewTiles)
      {
        plVec2 tilePos = plVec2((float)newTile.m_iPosX, (float)newTile.m_iPosY);
        newTile.m_fDistanceToCamera = plMath::MaxValue<float>();

        for (auto& visibleComponent : m_VisibleComponents)
        {
          plVec2 cameraPos = visibleComponent.m_vCameraPosition.GetAsVec2() / newTile.m_fTileSize;

          float fDistance = (tilePos - cameraPos).GetLengthSquared();
          newTile.m_fDistanceToCamera = plMath::Min(newTile.m_fDistanceToCamera, fDistance);
        }
      }

      // Sort by distance, larger distances come first since new tiles are processed in reverse order.
      m_NewTiles.Sort([](auto& ref_tileA, auto& ref_tileB) { return ref_tileA.m_fDistanceToCamera > ref_tileB.m_fDistanceToCamera; });
    }

    ClearVisibleComponents();
  }

  // Debug draw tiles
  if (cvar_ProcGenVisTiles)
  {
    plStringBuilder sb;
    sb.SetFormat("Procedural Placement Stats:\nNum Tiles to process: {}", m_NewTiles.GetCount());

    plColor textColor = plColorScheme::LightUI(plColorScheme::Grape);
    plDebugRenderer::DrawInfoText(GetWorld(), plDebugTextPlacement::TopLeft, "ProcPlaceStats", sb, textColor);

    for (plUInt32 i = 0; i < m_NewTiles.GetCount(); ++i)
    {
      DebugDrawTile(m_NewTiles[i], textColor, m_NewTiles.GetCount() - i - 1);
    }

    for (auto& activeTile : m_ActiveTiles)
    {
      if (!activeTile.IsValid())
        continue;

      DebugDrawTile(activeTile.GetDesc(), activeTile.GetDebugColor());
    }
  }

  // Allocate new tiles and placement tasks
  {
    PL_PROFILE_SCOPE("Allocate new tiles");

    while (!m_NewTiles.IsEmpty() && GetNumAllocatedProcessingTasks() < (plUInt32)cvar_ProcGenProcessingMaxTiles)
    {
      const PlacementTileDesc& newTile = m_NewTiles.PeekBack();

      plProcPlacementComponent* pComponent = nullptr;
      if (TryGetComponent(newTile.m_hComponent, pComponent))
      {
        auto& pOutput = pComponent->m_OutputContexts[newTile.m_uiOutputIndex].m_pOutput;
        plUInt32 uiNewTileIndex = AllocateTile(newTile, pOutput);

        AllocateProcessingTask(uiNewTileIndex);
      }

      m_NewTiles.PopBack();
    }
  }

  const plWorld* pWorld = GetWorld();

  // Update processing tasks
  if (GetWorldSimulationEnabled())
  {
    {
      PL_PROFILE_SCOPE("Prepare processing tasks");

      plHybridArray<PreparePlacementTask*, 16> prepareTasks;
      for (auto& processingTask : m_ProcessingTasks)
      {
        if (!processingTask.IsValid() || processingTask.IsScheduled())
          continue;

        auto& activeTile = m_ActiveTiles[processingTask.m_uiTileIndex];
        activeTile.PreparePlacementData(pWorld, pWorld->GetModuleReadOnly<plPhysicsWorldModuleInterface>(), *processingTask.m_pData);

        prepareTasks.PushBack(processingTask.m_pPrepareTask.Borrow());
      }

      if (!prepareTasks.IsEmpty())
      {
        Plasma::JobCounter prepareCounter(static_cast<plInt32>(prepareTasks.GetCount()));
        plHybridArray<Plasma::Job*, 16> jobs;
        jobs.SetCountUninitialized(prepareTasks.GetCount());

        for (plUInt32 i = 0; i < prepareTasks.GetCount(); ++i)
        {
          Plasma::Job* pJob = Plasma::JobSystem::AllocateJob();
          pJob->fn = [](Plasma::Job& job, plUInt32 /*uiWorkerIndex*/)
          {
            PreparePlacementTask* pTask = job.PayloadAs<PreparePlacementTask*>();
            Plasma::JobSystem::ScopedJobExecution scope(pTask->GetName(), /*bAllowWait=*/true);
            pTask->Execute();
          };
          pJob->counter = &prepareCounter;
          pJob->lane = static_cast<plUInt16>(Plasma::JobLane::Worker);
          pJob->flags = Plasma::JobFlags::HighPriority;
          pJob->PayloadAs<PreparePlacementTask*>() = prepareTasks[i];
          jobs[i] = pJob;
        }

        Plasma::JobSystem::SubmitBatch(jobs.GetData(), jobs.GetCount());
        Plasma::JobSystem::WaitForCounter(&prepareCounter, 0, Plasma::JobLane::Worker);
      }
    }

    {
      PL_PROFILE_SCOPE("Kickoff placement tasks");

      for (auto& processingTask : m_ProcessingTasks)
      {
        if (!processingTask.IsValid() || processingTask.IsScheduled())
          continue;

        processingTask.m_uiScheduledFrame = plRenderWorld::GetFrameCounter();
        processingTask.m_PlacementJobHandle = Plasma::JobSystem::DispatchTracked(
          [pTask = processingTask.m_pPlacementTask.Borrow()]() { pTask->Execute(); },
          Plasma::JobLane::Background, Plasma::JobFlags::HighPriority, processingTask.m_pPlacementTask->GetName());
      }
    }
  }
}

void plProcPlacementComponentManager::PlaceObjects(const plWorldModule::UpdateContext& context)
{
  m_SortedProcessingTasks.Clear();
  for (plUInt32 i = 0; i < m_ProcessingTasks.GetCount(); ++i)
  {
    auto& sortedTask = m_SortedProcessingTasks.ExpandAndGetRef();
    sortedTask.m_uiScheduledFrame = m_ProcessingTasks[i].m_uiScheduledFrame;
    sortedTask.m_uiTaskIndex = i;
  }

  m_SortedProcessingTasks.Sort([](auto& ref_taskA, auto& ref_taskB) { return ref_taskA.m_uiScheduledFrame < ref_taskB.m_uiScheduledFrame; });

  plUInt32 uiTotalNumPlacedObjects = 0;

  for (auto& sortedTask : m_SortedProcessingTasks)
  {
    auto& task = m_ProcessingTasks[sortedTask.m_uiTaskIndex];
    if (!task.IsValid() || !task.IsScheduled())
      continue;

    if (task.m_PlacementJobHandle.IsFinished())
    {
      plUInt32 uiPlacedObjects = 0;

      plUInt32 uiTileIndex = task.m_uiTileIndex;
      auto& activeTile = m_ActiveTiles[uiTileIndex];

      auto& tileDesc = activeTile.GetDesc();
      plProcPlacementComponent* pComponent = nullptr;
      if (TryGetComponent(tileDesc.m_hComponent, pComponent))
      {
        auto& outputContext = pComponent->m_OutputContexts[tileDesc.m_uiOutputIndex];

        plUInt64 uiTileKey = GetTileKey(tileDesc.m_iPosX, tileDesc.m_iPosY);
        if (auto pTile = outputContext.m_TileIndices.GetValue(uiTileKey))
        {
          const auto objectTransforms = task.m_pPlacementTask->GetOutputTransforms();
          bool bPlacementHandled = false;

          if (activeTile.GetOutput()->m_RenderMode == plProcPlacementRenderMode::Vegetation)
          {
            uiPlacedObjects = activeTile.PlaceVegetation(*GetWorld(), objectTransforms);
            // PlaceVegetation has already handled missing or refused types individually.
            bPlacementHandled = true;
          }
          else if (activeTile.GetOutput()->m_RenderMode == plProcPlacementRenderMode::GpuInstancedPrefab && cvar_ProcGenVegetationGpuInstancing && plGALDevice::GetDefaultDevice()->GetCapabilities().m_bSupportsIndirectDraw)
          {
            plHybridArray<FlattenedPrefabRenderData, 4> flattenedPrefabs;
            flattenedPrefabs.SetCount(activeTile.GetOutput()->m_ObjectsToPlace.GetCount());

            bool bCanFlattenAllPrefabs = true;
            for (plUInt32 uiPrefabIndex = 0; uiPrefabIndex < activeTile.GetOutput()->m_ObjectsToPlace.GetCount(); ++uiPrefabIndex)
            {
              auto flattenedPrefab = GetFlattenedPrefabData(activeTile.GetOutput()->m_ObjectsToPlace[uiPrefabIndex]);
              if (!flattenedPrefab.m_bValid)
              {
                bCanFlattenAllPrefabs = false;
                plStats::SetStat("ProcGen/Vegetation/LastFallbackReason", flattenedPrefab.m_RenderData.m_sFallbackReason);
                break;
              }

              flattenedPrefabs[uiPrefabIndex] = std::move(flattenedPrefab.m_RenderData);
            }

            if (bCanFlattenAllPrefabs)
            {
              uiPlacedObjects = activeTile.PlaceRenderData(objectTransforms, flattenedPrefabs);
              bPlacementHandled = uiPlacedObjects > 0;
            }
          }

          if (!bPlacementHandled)
          {
            uiPlacedObjects = activeTile.PlaceObjects(*GetWorld(), objectTransforms);
            if (activeTile.GetOutput()->m_RenderMode == plProcPlacementRenderMode::GpuInstancedPrefab)
              plStats::SetStat("ProcGen/Vegetation/FallbackSpawnedPrefabs", uiPlacedObjects);
          }

          pTile->m_uiIndex = uiPlacedObjects > 0 ? uiTileIndex : EmptyTileIndex;
          pTile->m_uiLastSeenFrame = plRenderWorld::GetFrameCounter();
        }
      }

      if (uiPlacedObjects == 0)
      {
        // mark tile for re-use
        DeallocateTile(uiTileIndex);
      }

      // mark task for re-use
      DeallocateProcessingTask(sortedTask.m_uiTaskIndex);

      uiTotalNumPlacedObjects += uiPlacedObjects;
    }

    if (uiTotalNumPlacedObjects >= static_cast<plUInt32>(plMath::Max(1, cvar_ProcGenProcessingMaxNewObjectsPerFrame.GetValue())))
    {
      break;
    }
  }
}

void plProcPlacementComponentManager::DebugDrawTile(const plProcGenInternal::PlacementTileDesc& desc, const plColor& color, plUInt32 uiQueueIndex)
{
  const plProcPlacementComponent* pComponent = nullptr;
  if (!TryGetComponent(desc.m_hComponent, pComponent))
    return;

  plBoundingBox bbox = desc.GetBoundingBox();
  plDebugRenderer::DrawLineBox(GetWorld(), bbox, color);

  plUInt64 uiAge = -1;
  auto& outputContext = pComponent->m_OutputContexts[desc.m_uiOutputIndex];
  if (auto pTile = outputContext.m_TileIndices.GetValue(GetTileKey(desc.m_iPosX, desc.m_iPosY)))
  {
    uiAge = plRenderWorld::GetFrameCounter() - pTile->m_uiLastSeenFrame;
  }

  plStringBuilder sb;
  if (uiQueueIndex != plInvalidIndex)
  {
    sb.SetFormat("Queue Index: {}\n", uiQueueIndex);
  }
  sb.AppendFormat("Age: {}\nDistance: {}", uiAge, desc.m_fDistanceToCamera);
  plDebugRenderer::Draw3DText(GetWorld(), sb, bbox.GetCenter(), color);
}

void plProcPlacementComponentManager::ExtractVegetationRenderData(const plProcPlacementComponent& component, plMsgExtractRenderData& ref_msg) const
{
  plUInt32 uiTotalInstances = 0;
  plUInt32 uiVisibleInstances = 0;
  plUInt32 uiDrawGroups = 0;

  const plComponentHandle hComponent = component.GetHandle();
  for (const auto& activeTile : m_ActiveTiles)
  {
    if (!activeTile.IsValid())
      continue;

    const auto& tileDesc = activeTile.GetDesc();
    if (tileDesc.m_hComponent != hComponent)
      continue;

    const plUInt32 uiTileInstances = activeTile.GetRenderInstanceCount();
    if (uiTileInstances == 0)
      continue;

    activeTile.ExtractRenderData(component, ref_msg);
    uiTotalInstances += uiTileInstances;
    uiVisibleInstances += uiTileInstances;
    uiDrawGroups += activeTile.GetRenderGroupCount();
  }

  if (uiDrawGroups > 0)
  {
    plStats::SetStat("ProcGen/Vegetation/TotalInstances", uiTotalInstances);
    plStats::SetStat("ProcGen/Vegetation/VisibleInstances", uiVisibleInstances);
    plStats::SetStat("ProcGen/Vegetation/IndirectDrawGroups", uiDrawGroups);
  }
}

void plProcPlacementComponentManager::AddComponent(plProcPlacementComponent* pComponent)
{
  auto& hResource = pComponent->GetResource();
  if (!hResource.IsValid())
  {
    return;
  }

  m_ComponentsToUpdate.PushBack(pComponent->GetHandle());
}

void plProcPlacementComponentManager::RemoveComponent(plProcPlacementComponent* pComponent)
{
  auto& hResource = pComponent->GetResource();
  if (!hResource.IsValid())
  {
    return;
  }

  RemoveTilesForComponent(pComponent);
}

plUInt32 plProcPlacementComponentManager::AllocateTile(const PlacementTileDesc& desc, plSharedPtr<const PlacementOutput>& pOutput)
{
  plUInt32 uiNewTileIndex = plInvalidIndex;
  if (!m_FreeTiles.IsEmpty())
  {
    uiNewTileIndex = m_FreeTiles.PeekBack();
    m_FreeTiles.PopBack();
  }
  else
  {
    uiNewTileIndex = m_ActiveTiles.GetCount();
    m_ActiveTiles.ExpandAndGetRef();
  }

  m_ActiveTiles[uiNewTileIndex].Initialize(desc, pOutput);
  return uiNewTileIndex;
}

void plProcPlacementComponentManager::DeallocateTile(plUInt32 uiTileIndex)
{
  m_ActiveTiles[uiTileIndex].Deinitialize(*GetWorld());
  m_FreeTiles.PushBack(uiTileIndex);
}

plUInt32 plProcPlacementComponentManager::AllocateProcessingTask(plUInt32 uiTileIndex)
{
  plUInt32 uiNewTaskIndex = plInvalidIndex;
  if (!m_FreeProcessingTasks.IsEmpty())
  {
    uiNewTaskIndex = m_FreeProcessingTasks.PeekBack();
    m_FreeProcessingTasks.PopBack();
  }
  else
  {
    uiNewTaskIndex = m_ProcessingTasks.GetCount();
    auto& newTask = m_ProcessingTasks.ExpandAndGetRef();

    newTask.m_pData = PL_DEFAULT_NEW(PlacementData);

    plStringBuilder sName;
    sName.SetFormat("Prepare Task {}", uiNewTaskIndex);
    newTask.m_pPrepareTask = PL_DEFAULT_NEW(PreparePlacementTask, newTask.m_pData.Borrow(), sName);

    sName.SetFormat("Placement Task {}", uiNewTaskIndex);
    newTask.m_pPlacementTask = PL_DEFAULT_NEW(PlacementTask, newTask.m_pData.Borrow(), sName);
  }

  m_ProcessingTasks[uiNewTaskIndex].m_uiTileIndex = uiTileIndex;
  return uiNewTaskIndex;
}

void plProcPlacementComponentManager::DeallocateProcessingTask(plUInt32 uiTaskIndex)
{
  auto& task = m_ProcessingTasks[uiTaskIndex];
  if (task.IsScheduled())
  {
    task.m_PlacementJobHandle.Wait();
  }

  task.m_pData->Clear();
  task.m_pPrepareTask->Clear();
  task.m_pPlacementTask->Clear();
  task.Invalidate();

  m_FreeProcessingTasks.PushBack(uiTaskIndex);
}

plUInt32 plProcPlacementComponentManager::GetNumAllocatedProcessingTasks() const
{
  return m_ProcessingTasks.GetCount() - m_FreeProcessingTasks.GetCount();
}

void plProcPlacementComponentManager::RemoveTilesForComponent(plProcPlacementComponent* pComponent, bool* out_bAnyObjectsRemoved /*= nullptr*/)
{
  plComponentHandle hComponent = pComponent->GetHandle();

  for (plUInt32 uiNewTileIndex = 0; uiNewTileIndex < m_NewTiles.GetCount(); ++uiNewTileIndex)
  {
    if (m_NewTiles[uiNewTileIndex].m_hComponent == hComponent)
    {
      m_NewTiles.RemoveAtAndSwap(uiNewTileIndex);
      --uiNewTileIndex;
    }
  }

  for (plUInt32 uiTileIndex = 0; uiTileIndex < m_ActiveTiles.GetCount(); ++uiTileIndex)
  {
    auto& activeTile = m_ActiveTiles[uiTileIndex];
    if (!activeTile.IsValid())
      continue;

    auto& tileDesc = activeTile.GetDesc();
    if (tileDesc.m_hComponent == hComponent)
    {
      if (out_bAnyObjectsRemoved != nullptr && !m_ActiveTiles[uiTileIndex].GetPlacedObjects().IsEmpty())
      {
        *out_bAnyObjectsRemoved = true;
      }

      DeallocateTile(uiTileIndex);

      for (plUInt32 i = 0; i < m_ProcessingTasks.GetCount(); ++i)
      {
        auto& taskInfo = m_ProcessingTasks[i];
        if (taskInfo.m_uiTileIndex == uiTileIndex)
        {
          DeallocateProcessingTask(i);
        }
      }
    }
  }
}

void plProcPlacementComponentManager::OnResourceEvent(const plResourceEvent& resourceEvent)
{
  if (resourceEvent.m_Type != plResourceEvent::Type::ResourceContentUnloading || resourceEvent.m_pResource->GetReferenceCount() == 0)
    return;

  const plResource* pResource = resourceEvent.m_pResource;
  const bool bPrefab = plDynamicCast<const plPrefabResource*>(pResource) != nullptr;
  const bool bGeometry = plDynamicCast<const plMeshResource*>(pResource) != nullptr || plDynamicCast<const plMaterialResource*>(pResource) != nullptr;
  if (!bPrefab && !bGeometry && plDynamicCast<const plProcGenGraphResource*>(pResource) == nullptr)
    return;

  const plUInt64 uiResource = pResource->GetResourceIDHash();
  if (bPrefab || bGeometry)
  {
    PL_LOCK(s_FlattenedPrefabMutex);
    ++s_uiPrefabGeneration;
    if (bPrefab)
      s_FlattenedPrefabCache.Remove(pResource->GetResourceID());
    else if (!s_FlattenedPrefabCache.IsEmpty())
      s_ChangedRenderResources.Insert(uiResource);
  }

  PL_LOCK(m_ReloadMutex);
  m_ReloadedResources.Insert(uiResource);
}

void plProcPlacementComponentManager::AddVisibleComponent(const plComponentHandle& hComponent, const plVec3& cameraPosition, const plVec3& cameraDirection) const
{
  PL_LOCK(m_VisibleComponentsMutex);

  for (auto& visibleComponent : m_VisibleComponents)
  {
    if (visibleComponent.m_hComponent == hComponent && visibleComponent.m_vCameraPosition == cameraPosition && visibleComponent.m_vCameraDirection == cameraDirection)
    {
      return;
    }
  }

  auto& visibleComponent = m_VisibleComponents.ExpandAndGetRef();
  visibleComponent.m_hComponent = hComponent;
  visibleComponent.m_vCameraPosition = cameraPosition;
  visibleComponent.m_vCameraDirection = cameraDirection;
}

void plProcPlacementComponentManager::ClearVisibleComponents()
{
  m_VisibleComponents.Clear();
}

//////////////////////////////////////////////////////////////////////////

// clang-format off
PL_BEGIN_STATIC_REFLECTED_TYPE(plProcGenBoxExtents, plNoBase, 1, plRTTIDefaultAllocator<plProcGenBoxExtents>)
{
  PL_BEGIN_PROPERTIES
  {
    PL_MEMBER_PROPERTY("Offset", m_vOffset),
    PL_MEMBER_PROPERTY("Rotation", m_Rotation),
    PL_MEMBER_PROPERTY("Extents", m_vExtents)->AddAttributes(new plDefaultValueAttribute(plVec3(10.0f)), new plClampValueAttribute(plVec3(0), plVariant())),
  }
  PL_END_PROPERTIES;
  PL_BEGIN_ATTRIBUTES
  {
    new plBoxManipulatorAttribute("Extents", 1.0f, false, "Offset", "Rotation"),
    new plBoxVisualizerAttribute("Extents", 1.0f, plColorScheme::LightUI(plColorScheme::Blue), nullptr, plVisualizerAnchor::Center, plVec3(1.0f), "Offset", "Rotation"),
    new plTransformManipulatorAttribute("Offset", "Rotation"),
  }
  PL_END_ATTRIBUTES;
}
PL_END_STATIC_REFLECTED_TYPE;

PL_BEGIN_COMPONENT_TYPE(plProcPlacementComponent, 1, plComponentMode::Static)
{
  PL_BEGIN_PROPERTIES
  {
    PL_ACCESSOR_PROPERTY("Resource", GetResourceFile, SetResourceFile)->AddAttributes(new plAssetBrowserAttribute("CompatibleAsset_ProcGen_Graph")),
    PL_ARRAY_ACCESSOR_PROPERTY("BoxExtents", BoxExtents_GetCount, BoxExtents_GetValue, BoxExtents_SetValue, BoxExtents_Insert, BoxExtents_Remove),
  }
  PL_END_PROPERTIES;
  PL_BEGIN_MESSAGEHANDLERS
  {
    PL_MESSAGE_HANDLER(plMsgUpdateLocalBounds, OnUpdateLocalBounds),
    PL_MESSAGE_HANDLER(plMsgExtractRenderData, OnMsgExtractRenderData),
  }
  PL_END_MESSAGEHANDLERS;
  PL_BEGIN_ATTRIBUTES
  {
    new plCategoryAttribute("Construction/Procedural Generation"),
  }
  PL_END_ATTRIBUTES;
}
PL_END_COMPONENT_TYPE
// clang-format on

plProcPlacementComponent::plProcPlacementComponent() = default;
plProcPlacementComponent::~plProcPlacementComponent() = default;
plProcPlacementComponent& plProcPlacementComponent::operator=(plProcPlacementComponent&& other) = default;

void plProcPlacementComponent::OnActivated()
{
  UpdateBoundsAndTiles();
}

void plProcPlacementComponent::OnDeactivated()
{
  GetOwner()->UpdateLocalBounds();

  m_Bounds.Clear();
  m_OutputContexts.Clear();

  auto pManager = static_cast<plProcPlacementComponentManager*>(GetOwningManager());
  pManager->RemoveComponent(this);
}

void plProcPlacementComponent::SetResourceFile(const char* szFile)
{
  plProcGenGraphResourceHandle hResource;

  if (!plStringUtils::IsNullOrEmpty(szFile))
  {
    hResource = plResourceManager::LoadResource<plProcGenGraphResource>(szFile);
    plResourceManager::PreloadResource(hResource);
  }

  SetResource(hResource);
}

const char* plProcPlacementComponent::GetResourceFile() const
{
  if (!m_hResource.IsValid())
    return "";

  return m_hResource.GetResourceID();
}

void plProcPlacementComponent::SetResource(const plProcGenGraphResourceHandle& hResource)
{
  auto pManager = static_cast<plProcPlacementComponentManager*>(GetOwningManager());

  if (IsActiveAndInitialized())
  {
    pManager->RemoveComponent(this);
  }

  m_hResource = hResource;

  if (IsActiveAndInitialized())
  {
    pManager->AddComponent(this);
  }
}

void plProcPlacementComponent::OnUpdateLocalBounds(plMsgUpdateLocalBounds& ref_msg)
{
  if (m_BoxExtents.IsEmpty())
    return;

  plBoundingBoxSphere bounds = plBoundingBoxSphere::MakeInvalid();

  for (auto& boxExtent : m_BoxExtents)
  {
    plBoundingBoxSphere localBox = plBoundingBoxSphere::MakeFromBox(plBoundingBox::MakeFromMinMax(-boxExtent.m_vExtents * 0.5f, boxExtent.m_vExtents * 0.5f));
    localBox.Transform(plTransform(boxExtent.m_vOffset, boxExtent.m_Rotation).GetAsMat4());

    bounds.ExpandToInclude(localBox);
  }

  ref_msg.AddBounds(bounds, GetOwner()->IsDynamic() ? plDefaultSpatialDataCategories::RenderDynamic : plDefaultSpatialDataCategories::RenderStatic);
}

void plProcPlacementComponent::OnMsgExtractRenderData(plMsgExtractRenderData& ref_msg) const
{
  if (ref_msg.m_pView->GetCameraUsageHint() == plCameraUsageHint::MainView || ref_msg.m_pView->GetCameraUsageHint() == plCameraUsageHint::EditorView)
  {
    const plCamera* pCamera = ref_msg.m_pView->GetCullingCamera();

    plVec3 cameraPosition = pCamera->GetCenterPosition();
    plVec3 cameraDirection = pCamera->GetCenterDirForwards();

    if (m_hResource.IsValid())
    {
      auto pManager = static_cast<const plProcPlacementComponentManager*>(GetOwningManager());
      pManager->AddVisibleComponent(GetHandle(), cameraPosition, cameraDirection);
    }
  }

  if (m_hResource.IsValid())
  {
    auto pManager = static_cast<const plProcPlacementComponentManager*>(GetOwningManager());
    pManager->ExtractVegetationRenderData(*this, ref_msg);
  }
}

void plProcPlacementComponent::SerializeComponent(plWorldWriter& inout_stream) const
{
  SUPER::SerializeComponent(inout_stream);

  plStreamWriter& s = inout_stream.GetStream();

  s << m_hResource;
  s.WriteArray(m_BoxExtents).IgnoreResult();
}

void plProcPlacementComponent::DeserializeComponent(plWorldReader& inout_stream)
{
  SUPER::DeserializeComponent(inout_stream);
  // const plUInt32 uiVersion = stream.GetComponentTypeVersion(GetStaticRTTI());
  plStreamReader& s = inout_stream.GetStream();

  s >> m_hResource;
  s.ReadArray(m_BoxExtents).IgnoreResult();
}

plUInt32 plProcPlacementComponent::BoxExtents_GetCount() const
{
  return m_BoxExtents.GetCount();
}

const plProcGenBoxExtents& plProcPlacementComponent::BoxExtents_GetValue(plUInt32 uiIndex) const
{
  return m_BoxExtents[uiIndex];
}

void plProcPlacementComponent::BoxExtents_SetValue(plUInt32 uiIndex, const plProcGenBoxExtents& value)
{
  m_BoxExtents.EnsureCount(uiIndex + 1);
  m_BoxExtents[uiIndex] = value;

  UpdateBoundsAndTiles();
}

void plProcPlacementComponent::BoxExtents_Insert(plUInt32 uiIndex, const plProcGenBoxExtents& value)
{
  m_BoxExtents.InsertAt(uiIndex, value);

  UpdateBoundsAndTiles();
}

void plProcPlacementComponent::BoxExtents_Remove(plUInt32 uiIndex)
{
  m_BoxExtents.RemoveAtAndCopy(uiIndex);

  UpdateBoundsAndTiles();
}

void plProcPlacementComponent::UpdateBoundsAndTiles()
{
  if (IsActiveAndInitialized())
  {
    auto pManager = static_cast<plProcPlacementComponentManager*>(GetOwningManager());

    pManager->RemoveComponent(this);

    GetOwner()->UpdateLocalBounds();

    m_Bounds.Clear();
    m_OutputContexts.Clear();

    plSimdTransform ownerTransform = GetOwner()->GetGlobalTransformSimd();
    for (auto& boxExtent : m_BoxExtents)
    {
      plSimdTransform localBoxTransform;
      localBoxTransform.m_Position = plSimdConversion::ToVec3(boxExtent.m_vOffset);
      localBoxTransform.m_Rotation = plSimdConversion::ToQuat(boxExtent.m_Rotation);
      localBoxTransform.m_Scale = plSimdConversion::ToVec3(boxExtent.m_vExtents * 0.5f);

      plSimdTransform finalBoxTransform;
      finalBoxTransform = plSimdTransform::MakeGlobalTransform(ownerTransform, localBoxTransform);

      plSimdMat4f finalBoxMat = finalBoxTransform.GetAsMat4();

      plSimdBBox globalBox(plSimdVec4f(-1.0f), plSimdVec4f(1.0f));
      globalBox.Transform(finalBoxMat);

      auto& bounds = m_Bounds.ExpandAndGetRef();
      bounds.m_GlobalBoundingBox = globalBox;
      bounds.m_GlobalToLocalBoxTransform = finalBoxMat.GetInverse();
    }

    pManager->AddComponent(this);
  }
}

//////////////////////////////////////////////////////////////////////////

plResult plProcGenBoxExtents::Serialize(plStreamWriter& inout_stream) const
{
  inout_stream << m_vOffset;
  inout_stream << m_Rotation;
  inout_stream << m_vExtents;

  return PL_SUCCESS;
}

plResult plProcGenBoxExtents::Deserialize(plStreamReader& inout_stream)
{
  inout_stream >> m_vOffset;
  inout_stream >> m_Rotation;
  inout_stream >> m_vExtents;

  return PL_SUCCESS;
}
