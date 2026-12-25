// P6 building garrison implementation fragment, included by RTSCombatSimulation.cpp.
// Plain C++ state only: no reflection, no replication, per-match state owned by URTSCombatSimulation.

namespace RTSGarrison
{
	constexpr float HalfWidth = 650.0f;
	constexpr float HalfHeight = 500.0f;
	constexpr float CaptureGoalSeconds = 3.0f;
	// Reuses the existing light cover tier (same values as Container light cover: 0.80 / 0.60).
	constexpr float LightCoverDamageScale = 0.80f;
	constexpr float LightCoverSuppressionScale = 0.60f;
	constexpr double SlotArrivalRadius = 45.0;
	constexpr double SlotProtectRadius = 90.0;
	constexpr double SlotLeaveRadius = 150.0;
	constexpr double DestinationTolerance = 25.0;

	FVector MakeCenter()
	{
		return FVector(-200.0, -2450.0, 2.0);
	}

	FVector MakeExit()
	{
		return FVector(-1650.0, -2500.0, 2.0);
	}

	// P6 west lift door geometry (world): center (-815, -2450), clear opening 790 cm between posts.
	constexpr float DoorHalfClear = 395.0f;
	constexpr float DoorDurationSeconds = 0.8f;
	constexpr float DoorCloseDelaySeconds = 0.6f;
	constexpr float DoorRequestTtlSeconds = 0.4f;

	inline FName MakeDoorRequester(const TCHAR* Kind, FName GroupKey)
	{
		return FName(*FString::Printf(TEXT("%s_%s"), Kind, *GroupKey.ToString()));
	}
	// Threshold safety zone: any living unit whose body overlaps the doorway keeps it open.
	// Nearest interior slot is 225 cm east of the door plane and closest spawn is 331 cm west, both outside the 190 cm half-depth.
	constexpr float DoorSafeHalfDepth = 190.0f;
	constexpr float DoorSafeHalfWidth = DoorHalfClear + 100.0f;
	constexpr uint8 DoorPhaseClosed = 0;
	constexpr uint8 DoorPhaseOpening = 1;
	constexpr uint8 DoorPhaseOpen = 2;
	constexpr uint8 DoorPhaseClosing = 3;

	FVector MakeDoorLocation()
	{
		return FVector(-815.0, -2450.0, 2.0);
	}

	const TCHAR* DoorPhaseLabel(uint8 Phase)
	{
		switch (Phase)
		{
		case DoorPhaseOpening: return TEXT("Opening");
		case DoorPhaseOpen: return TEXT("Open");
		case DoorPhaseClosing: return TEXT("Closing");
		default: return TEXT("Closed");
		}
	}

	// Fixed 3 columns x 2 rows, six slots, offsets (+/-390, +/-195) from the outpost center.
	void BuildSlots(TArray<FVector>& OutSlots)
	{
		const FVector Center = MakeCenter();
		OutSlots.Reset();
		OutSlots.Reserve(6);
		const double XOffsets[3] = { -390.0, 0.0, 390.0 };
		const double YOffsets[2] = { -195.0, 195.0 };
		for (int32 Col = 0; Col < 3; ++Col)
		{
			for (int32 Row = 0; Row < 2; ++Row)
			{
				OutSlots.Add(FVector(Center.X + XOffsets[Col], Center.Y + YOffsets[Row], Center.Z));
			}
		}
	}

	// Pure request rule shared by live validation and RTS.GarrisonProbe.
	ERTSGarrisonRequestResult EvaluateRequest(bool bEnabled, bool bPaused, bool bBriefing, bool bTerminal,
		bool bFriendly, bool bRetreating, int32 AliveCount, bool bOwnActive, bool bOtherActive, bool bDestinationValid)
	{
		if (!bEnabled) { return ERTSGarrisonRequestResult::Disabled; }
		if (bPaused) { return ERTSGarrisonRequestResult::Paused; }
		if (bBriefing) { return ERTSGarrisonRequestResult::Briefing; }
		if (bTerminal) { return ERTSGarrisonRequestResult::Terminal; }
		if (!bFriendly) { return ERTSGarrisonRequestResult::NotFriendly; }
		if (bRetreating) { return ERTSGarrisonRequestResult::Retreating; }
		if (AliveCount <= 0) { return ERTSGarrisonRequestResult::Empty; }
		if (!bDestinationValid) { return ERTSGarrisonRequestResult::InvalidDestination; }
		if (bOwnActive) { return ERTSGarrisonRequestResult::AlreadyInside; }
		if (bOtherActive) { return ERTSGarrisonRequestResult::OccupiedByOther; }
		return ERTSGarrisonRequestResult::Ok;
	}

	// Pure capture rule shared by live update and RTS.GarrisonProbe.
	// One side uncontested for CaptureGoalSeconds captures ownership; contested freezes progress;
	// empty resets progress and interrupts capture while keeping the previous owner.
	void AdvanceCapture(FRTSGarrisonCaptureState& State, float Dt, bool bFriendlyPresent, bool bEnemyPresent)
	{
		State.bFriendlyPresent = bFriendlyPresent;
		State.bEnemyPresent = bEnemyPresent;
		State.bContested = bFriendlyPresent && bEnemyPresent;
		if (!FMath::IsFinite(Dt) || Dt <= 0.0f)
		{
			return;
		}
		if (State.bContested)
		{
			return;
		}
		if (bFriendlyPresent && !bEnemyPresent)
		{
			if (State.CapturingSide != ERTSCaptureOwner::Friendly)
			{
				State.CapturingSide = ERTSCaptureOwner::Friendly;
				State.ProgressSeconds = 0.0f;
			}
			State.ProgressSeconds = FMath::Min(CaptureGoalSeconds, State.ProgressSeconds + Dt);
			if (State.ProgressSeconds >= CaptureGoalSeconds - 1.0e-4f)
			{
				State.Owner = ERTSCaptureOwner::Friendly;
				State.ProgressSeconds = CaptureGoalSeconds;
			}
		}
		else if (bEnemyPresent && !bFriendlyPresent)
		{
			if (State.CapturingSide != ERTSCaptureOwner::Enemy)
			{
				State.CapturingSide = ERTSCaptureOwner::Enemy;
				State.ProgressSeconds = 0.0f;
			}
			State.ProgressSeconds = FMath::Min(CaptureGoalSeconds, State.ProgressSeconds + Dt);
			if (State.ProgressSeconds >= CaptureGoalSeconds - 1.0e-4f)
			{
				State.Owner = ERTSCaptureOwner::Enemy;
				State.ProgressSeconds = CaptureGoalSeconds;
			}
		}
		else
		{
			State.CapturingSide = ERTSCaptureOwner::None;
			State.ProgressSeconds = 0.0f;
		}
	}
}

void URTSCombatSimulation::ResetGarrisonState()
{
	if (AActor* OldDoorActor = Garrison.DoorActor.Get())
	{
		if (IsValid(OldDoorActor))
		{
			ARTSGameMode::ApplyCampaignOutpostDoor(OldDoorActor, 0.0f);
		}
	}
	// New round: independent door state (alpha/phase/requests/observation/crossing counters) starts clean and closed.
	Garrison = FGarrisonState{};
	Garrison.Center = RTSGarrison::MakeCenter();
	Garrison.HalfWidth = RTSGarrison::HalfWidth;
	Garrison.HalfHeight = RTSGarrison::HalfHeight;
	Garrison.ExitLocation = RTSGarrison::MakeExit();
	RTSGarrison::BuildSlots(Garrison.SlotLocations);
	Garrison.SlotUnitKeys.Init(NAME_None, Garrison.SlotLocations.Num());
}

void URTSCombatSimulation::InitializeGarrisonForScenario()
{
	ResetGarrisonState();
	Garrison.bEnabled = IsTestCombatMap() && bCampaignEnabled;
}

bool URTSCombatSimulation::IsGarrisonEnabled() const
{
	return Garrison.bEnabled;
}

bool URTSCombatSimulation::IsGroupGarrisonActive(FName GroupKey) const
{
	return Garrison.bEnabled && !GroupKey.IsNone() && Garrison.ReservedGroup == GroupKey;
}

FVector URTSCombatSimulation::GetGarrisonCenter() const
{
	return Garrison.Center;
}

const TArray<FVector>& URTSCombatSimulation::GetGarrisonSlotLocations() const
{
	return Garrison.SlotLocations;
}

bool URTSCombatSimulation::IsCampaignOutpostDoorActive() const
{
	return Garrison.bEnabled && bCampaignEnabled && IsTestCombatMap();
}

FVector URTSCombatSimulation::GetCampaignOutpostDoorLocation() const
{
	return RTSGarrison::MakeDoorLocation();
}

float URTSCombatSimulation::GetCampaignOutpostDoorHalfClear() const
{
	return RTSGarrison::DoorHalfClear;
}

bool URTSCombatSimulation::IsPointInsideCampaignOutpost(const FVector& Point) const
{
	if (!Garrison.bEnabled)
	{
		return false;
	}
	const FVector Door = RTSGarrison::MakeDoorLocation();
	// Interior volume bounded by the west door plane and the inner faces of the N/S/E walls.
	const float InteriorMaxX = Garrison.Center.X + Garrison.HalfWidth - 55.0f;
	const float InteriorHalfY = Garrison.HalfHeight - 55.0f;
	return Point.X > Door.X + 20.0f && Point.X < InteriorMaxX
		&& FMath::Abs(Point.Y - Garrison.Center.Y) < InteriorHalfY;
}

void URTSCombatSimulation::RequestCampaignOutpostDoor(FName Requester)
{
	if (!IsCampaignOutpostDoorActive())
	{
		return;
	}
	if (Requester.IsNone())
	{
		Requester = FName(TEXT("Anonymous"));
	}
	Garrison.DoorRequests.Add(Requester, Garrison.DoorClock);
}

bool URTSCombatSimulation::IsCampaignOutpostDoorFullyOpen() const
{
	if (!IsCampaignOutpostDoorActive())
	{
		return true;
	}
	if (!Garrison.DoorActor.IsValid())
	{
		// Decor not present yet: no blocking panel exists in the world.
		return true;
	}
	return Garrison.DoorAlpha >= 0.999f;
}

float URTSCombatSimulation::GetCampaignOutpostDoorAlpha() const
{
	return Garrison.DoorAlpha;
}

ERTSDoorWaitType URTSCombatSimulation::GetGroupDoorWaitType(FName GroupKey) const
{
	if (Garrison.DoorCoverWait.Contains(GroupKey))
	{
		return ERTSDoorWaitType::Cover;
	}
	const FSquadState* Squad = FindSquad(GroupKey);
	if (Squad && Squad->bRetreatDoorPending)
	{
		return ERTSDoorWaitType::Retreat;
	}
	return ERTSDoorWaitType::None;
}

bool URTSCombatSimulation::HasAliveMemberInsideCampaignOutpost(FName GroupKey) const
{
	if (!Garrison.bEnabled || GroupKey.IsNone())
	{
		return false;
	}
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.GroupKey != GroupKey || IsArmoredVehicleUnit(Unit))
		{
			continue;
		}
		const ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (Actor && !Actor->IsActorBeingDestroyed() && !Actor->IsArmoredVehicle() && IsPointInsideCampaignOutpost(Actor->GetActorLocation()))
		{
			return true;
		}
	}
	return false;
}

bool URTSCombatSimulation::HasOtherAliveMemberInsideCampaignOutpost(FName GroupKey) const
{
	if (!Garrison.bEnabled || GroupKey.IsNone())
	{
		return false;
	}
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.GroupKey == GroupKey || IsArmoredVehicleUnit(Unit))
		{
			continue;
		}
		const ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (Actor && !Actor->IsActorBeingDestroyed() && !Actor->IsArmoredVehicle() && IsPointInsideCampaignOutpost(Actor->GetActorLocation()))
		{
			return true;
		}
	}
	return false;
}

void URTSCombatSimulation::CancelCoverDoorWait(FName GroupKey, const TCHAR* Reason)
{
	if (Garrison.DoorCoverWait.Remove(GroupKey) > 0)
	{
		UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Cover phase=cancel group=%s reason=%s t=%.2f"),
			*GroupKey.ToString(), Reason ? Reason : TEXT("unknown"), ElapsedSeconds);
	}
}

void URTSCombatSimulation::CancelRetreatDoorWait(FSquadState& Squad, const TCHAR* Reason)
{
	if (!Squad.bRetreatDoorPending)
	{
		return;
	}
	Squad.bRetreatDoorPending = false;
	if (Squad.Faction == ERTSCombatFaction::Friendly)
	{
		UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Retreat phase=cancel group=%s reason=%s t=%.2f"),
			*Squad.GroupKey.ToString(), Reason ? Reason : TEXT("unknown"), ElapsedSeconds);
	}
}

void URTSCombatSimulation::CancelGroupDoorWaits(FName GroupKey, const TCHAR* Reason)
{
	CancelCoverDoorWait(GroupKey, Reason);
	if (FSquadState* Squad = FindSquad(GroupKey))
	{
		CancelRetreatDoorWait(*Squad, Reason);
	}
}

void URTSCombatSimulation::SyncCampaignOutpostFog()
{
	if (!FogState.IsActive() || !Garrison.bEnabled)
	{
		return;
	}
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	const FRTSFogGridInfo& Info = FogState.GetGridInfo();
	const FRTSFogConfig& Config = FogState.GetConfig();
	if (Info.Width <= 0 || Info.Height <= 0)
	{
		return;
	}
	TArray<uint16> Heights = FogState.GetWallHeightArray();
	if (Heights.Num() != Info.TotalCells || Config.CellSize <= 0.0f)
	{
		return;
	}
	const FVector Center = Garrison.Center;
	const FIntPoint CellMin = FogState.WorldToCell(FVector(Center.X - Garrison.HalfWidth - 150.0f, Center.Y - Garrison.HalfHeight - 150.0f, 0.0));
	const FIntPoint CellMax = FogState.WorldToCell(FVector(Center.X + Garrison.HalfWidth + 150.0f, Center.Y + Garrison.HalfHeight + 150.0f, 0.0));
	FCollisionQueryParams Params(SCENE_QUERY_STAT(RTSP6DoorFogSync), false);
	const FCollisionObjectQueryParams ObjectParams(ECC_WorldStatic);
	int32 ChangedCells = 0;
	for (int32 Y = FMath::Max(0, CellMin.Y - 1); Y <= FMath::Min(Info.Height - 1, CellMax.Y + 1); ++Y)
	{
		for (int32 X = FMath::Max(0, CellMin.X - 1); X <= FMath::Min(Info.Width - 1, CellMax.X + 1); ++X)
		{
			const FVector CellCenter = FogState.GetCellCenter2D(X, Y);
			const float SampleOffset = Config.CellSize / 3.0f;
			float NewHeight = 0.0f;
			// 3x3 vertical samples per cell so thin outpost walls (40 cm) and the door panel (18 cm) cannot fall between cell centers.
			for (int32 SampleY = -1; SampleY <= 1; ++SampleY)
			{
				for (int32 SampleX = -1; SampleX <= 1; ++SampleX)
				{
					const float SamplePosX = CellCenter.X + SampleX * SampleOffset;
					const float SamplePosY = CellCenter.Y + SampleY * SampleOffset;
					FHitResult Hit;
					if (World->LineTraceSingleByObjectType(Hit, FVector(SamplePosX, SamplePosY, Config.WallSampleTopZ),
						FVector(SamplePosX, SamplePosY, Config.WallSampleBottomZ), ObjectParams, Params))
					{
						NewHeight = FMath::Max(NewHeight, FMath::Clamp(Hit.ImpactPoint.Z, 0.0f, 65535.0f));
					}
				}
			}
			const uint16 Rounded = static_cast<uint16>(FMath::RoundToInt(NewHeight));
			const int32 Index = FogState.CellIndex(X, Y);
			if (Index != INDEX_NONE && Heights[Index] != Rounded)
			{
				Heights[Index] = Rounded;
				++ChangedCells;
			}
		}
	}
	if (ChangedCells > 0)
	{
		// SetWallHeights only refreshes the obstacle mask/counter; explored state and per-unit memory stay untouched.
		FogState.SetWallHeights(Heights);
		UE_LOG(LogTemp, Display, TEXT("[P6Door] fog_sync changedCells=%d obstacles=%d exploredF=%d memoryF=%d"),
			ChangedCells, FogState.GetObstacleCellCount(), FogState.GetFactionState(0).ExploredCellCount, FogState.GetFactionState(0).Memory.Num());
	}
}

void URTSCombatSimulation::UpdateCampaignOutpostDoor(float DeltaTime, bool bAdvance)
{
	if (!IsCampaignOutpostDoorActive())
	{
		return;
	}
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	AActor* DoorActor = Garrison.DoorActor.Get();
	if (!IsValid(DoorActor))
	{
		DoorActor = ARTSGameMode::FindCampaignOutpost(World);
		Garrison.DoorActor = DoorActor;
		if (DoorActor)
		{
			ARTSGameMode::ApplyCampaignOutpostDoor(DoorActor, Garrison.DoorAlpha);
			Garrison.bDoorFogSynced = false;
			const FVector Door = RTSGarrison::MakeDoorLocation();
			UE_LOG(LogTemp, Display, TEXT("[P6Door] state=%s alpha=%.2f actor=bound door=(%.0f,%.0f) halfClear=%.0f duration=%.2fs"),
				RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, Door.X, Door.Y, RTSGarrison::DoorHalfClear, RTSGarrison::DoorDurationSeconds);
		}
	}
	if (!DoorActor)
	{
		return;
	}
	if (!Garrison.bDoorFogSynced)
	{
		// Outpost walls have appeared: refresh only the local fog obstacle cells; explored state and memory are preserved.
		SyncCampaignOutpostFog();
		Garrison.DoorLastFogAlpha = Garrison.DoorAlpha;
		Garrison.bDoorFogSynced = true;
	}
	if (!bAdvance)
	{
		return;
	}
	const float Dt = FMath::Clamp(DeltaTime, 0.0f, 0.25f);
	Garrison.DoorClock += Dt;
	for (auto It = Garrison.DoorRequests.CreateIterator(); It; ++It)
	{
		if (Garrison.DoorClock - It.Value() > RTSGarrison::DoorRequestTtlSeconds)
		{
			It.RemoveCurrent();
		}
	}
	const FVector Door = RTSGarrison::MakeDoorLocation();
	bool bSafeOccupied = false;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		const ARTSSelectionMember* UnitActor = Unit.Actor.Get();
		if (!UnitActor || UnitActor->IsActorBeingDestroyed() || UnitActor->IsArmoredVehicle())
		{
			continue;
		}
		const FVector Loc = UnitActor->GetActorLocation();
		if (FMath::Abs(Loc.X - Door.X) <= RTSGarrison::DoorSafeHalfDepth
			&& FMath::Abs(Loc.Y - Door.Y) <= RTSGarrison::DoorSafeHalfWidth)
		{
			bSafeOccupied = true;
			break;
		}
	}
	const bool bOpenRequested = !Garrison.DoorRequests.IsEmpty() || bSafeOccupied;
	if (bOpenRequested)
	{
		Garrison.DoorHoldSeconds = 0.0f;
	}
	else
	{
		Garrison.DoorHoldSeconds += Dt;
	}
	const float PreviousAlpha = Garrison.DoorAlpha;
	uint8 NewPhase = Garrison.DoorPhase;
	if (bOpenRequested)
	{
		if (Garrison.DoorAlpha < 1.0f)
		{
			Garrison.DoorAlpha = FMath::Min(1.0f, Garrison.DoorAlpha + Dt / RTSGarrison::DoorDurationSeconds);
			NewPhase = Garrison.DoorAlpha >= 0.999f ? RTSGarrison::DoorPhaseOpen : RTSGarrison::DoorPhaseOpening;
		}
		else
		{
			Garrison.DoorAlpha = 1.0f;
			NewPhase = RTSGarrison::DoorPhaseOpen;
		}
	}
	else if (Garrison.DoorHoldSeconds >= RTSGarrison::DoorCloseDelaySeconds)
	{
		if (Garrison.DoorAlpha > 0.0f)
		{
			Garrison.DoorAlpha = FMath::Max(0.0f, Garrison.DoorAlpha - Dt / RTSGarrison::DoorDurationSeconds);
			NewPhase = Garrison.DoorAlpha <= 0.001f ? RTSGarrison::DoorPhaseClosed : RTSGarrison::DoorPhaseClosing;
		}
		else
		{
			Garrison.DoorAlpha = 0.0f;
			NewPhase = RTSGarrison::DoorPhaseClosed;
		}
	}
	if (Garrison.DoorAlpha <= 0.0f)
	{
		Garrison.DoorAlpha = 0.0f;
	}
	if (NewPhase != Garrison.DoorPhase)
	{
		Garrison.DoorPhase = NewPhase;
		UE_LOG(LogTemp, Display, TEXT("[P6Door] state=%s alpha=%.2f t=%.2f requests=%d safeZone=%d hold=%.2f"),
			RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, ElapsedSeconds,
			Garrison.DoorRequests.Num(), bSafeOccupied ? 1 : 0, Garrison.DoorHoldSeconds);
	}
	if (!FMath::IsNearlyEqual(Garrison.DoorAlpha, PreviousAlpha, 1.0e-5f))
	{
		ARTSGameMode::ApplyCampaignOutpostDoor(DoorActor, Garrison.DoorAlpha);
	}
	// Keep local fog occlusion synced as the panel crosses the obstacle-height threshold and at fully closed/open.
	const float FogMinHeight = FogState.IsActive() ? FogState.GetConfig().ObstacleMinHeightCm : 100.0f;
	const float FogThresholdAlpha = (232.0f - FogMinHeight) / 242.0f;
	const bool bCrossedFogThreshold = (PreviousAlpha - FogThresholdAlpha) * (Garrison.DoorAlpha - FogThresholdAlpha) <= 0.0f;
	const bool bReachedEnd = (Garrison.DoorAlpha <= 0.0f && PreviousAlpha > 0.0f) || (Garrison.DoorAlpha >= 1.0f && PreviousAlpha < 1.0f);
	if (bCrossedFogThreshold || bReachedEnd)
	{
		SyncCampaignOutpostFog();
		Garrison.DoorLastFogAlpha = Garrison.DoorAlpha;
	}
	// Friendly door-plane crossing observation: one line per crossing, with actual position/direction/alpha (for wall-clip detection).
	for (const FUnit& Unit : Units)
	{
		if (Unit.Faction != ERTSCombatFaction::Friendly)
		{
			continue;
		}
		if (!Unit.bAlive)
		{
			Garrison.DoorUnitPrevLocations.Remove(Unit.UnitKey);
			continue;
		}
		const ARTSSelectionMember* UnitActor = Unit.Actor.Get();
		if (!UnitActor || UnitActor->IsActorBeingDestroyed() || UnitActor->IsArmoredVehicle())
		{
			Garrison.DoorUnitPrevLocations.Remove(Unit.UnitKey);
			continue;
		}
		const FVector Loc = UnitActor->GetActorLocation();
		FVector* Prev = Garrison.DoorUnitPrevLocations.Find(Unit.UnitKey);
		if (!Prev)
		{
			Garrison.DoorUnitPrevLocations.Add(Unit.UnitKey, Loc);
			continue;
		}
		const bool bPrevWest = Prev->X < Door.X;
		const bool bNowWest = Loc.X < Door.X;
		if (bPrevWest != bNowWest)
		{
			// Real door-plane intersection from the last and current positions filters out exterior walk-around crossings.
			const double SegmentDeltaX = Loc.X - Prev->X;
			const double PlaneT = FMath::Abs(SegmentDeltaX) > 1.0e-6 ? (Door.X - Prev->X) / SegmentDeltaX : 0.0;
			const FVector PlaneCross(Door.X, Prev->Y + (Loc.Y - Prev->Y) * PlaneT, Prev->Z + (Loc.Z - Prev->Z) * PlaneT);
			if (FMath::Abs(PlaneCross.Y - Garrison.Center.Y) <= Garrison.HalfHeight)
			{
				const bool bEntering = bPrevWest && !bNowWest;
				if (bEntering) { ++Garrison.DoorCrossingsIn; }
				else { ++Garrison.DoorCrossingsOut; }
				const bool bYInGap = FMath::Abs(PlaneCross.Y - Door.Y) <= RTSGarrison::DoorHalfClear;
				const bool bClipRisk = !bYInGap || Garrison.DoorAlpha < 0.999f;
				if (bClipRisk)
				{
					UE_LOG(LogTemp, Warning, TEXT("[P6Door] crossing unit=%s group=%s loc=(%.0f,%.0f,%.0f) dir=%s doorState=%s alpha=%.2f yInGap=%d clipRisk=%d in=%d out=%d"),
						*Unit.UnitKey.ToString(), *Unit.GroupKey.ToString(), PlaneCross.X, PlaneCross.Y, PlaneCross.Z,
						bEntering ? TEXT("In") : TEXT("Out"), RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha,
						bYInGap ? 1 : 0, bClipRisk ? 1 : 0, Garrison.DoorCrossingsIn, Garrison.DoorCrossingsOut);
				}
				else
				{
					UE_LOG(LogTemp, Display, TEXT("[P6Door] crossing unit=%s group=%s loc=(%.0f,%.0f,%.0f) dir=%s doorState=%s alpha=%.2f yInGap=%d clipRisk=%d in=%d out=%d"),
						*Unit.UnitKey.ToString(), *Unit.GroupKey.ToString(), PlaneCross.X, PlaneCross.Y, PlaneCross.Z,
						bEntering ? TEXT("In") : TEXT("Out"), RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha,
						bYInGap ? 1 : 0, bClipRisk ? 1 : 0, Garrison.DoorCrossingsIn, Garrison.DoorCrossingsOut);
				}
			}
		}
		*Prev = Loc;
	}
}

ERTSGarrisonRequestResult URTSCombatSimulation::ValidateGarrisonEnterOrder(FName GroupKey, const FVector& Destination) const
{
	UWorld* World = GetWorld();
	const FSquadState* Squad = FindSquad(GroupKey);
	const bool bFriendly = Squad && Squad->Faction == ERTSCombatFaction::Friendly;
	const bool bRetreating = Squad && (Squad->bRetreating || Squad->RetreatPhase != ERTSCombatRetreatPhase::None || Squad->bRetreatDoorPending);
	bool bMovementRetreating = false;
	if (World)
	{
		if (const URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>())
		{
			bMovementRetreating = Movement->IsRetreating(GroupKey);
		}
	}
	const bool bOwnActive = !Garrison.ReservedGroup.IsNone() && Garrison.ReservedGroup == GroupKey;
	const bool bOtherActive = (!Garrison.ReservedGroup.IsNone() && Garrison.ReservedGroup != GroupKey)
		|| HasOtherAliveMemberInsideCampaignOutpost(GroupKey);
	const bool bDestinationValid = !Destination.ContainsNaN()
		&& FVector::DistSquared2D(Destination, Garrison.Center) <= FMath::Square(RTSGarrison::DestinationTolerance)
		&& FMath::Abs(Destination.Z - Garrison.Center.Z) <= RTSGarrison::DestinationTolerance;
	const bool bEnabled = Garrison.bEnabled && bCampaignEnabled && IsTestCombatMap();
	const bool bPaused = World ? World->IsPaused() : true;
	const bool bTerminal = !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing;
	return RTSGarrison::EvaluateRequest(bEnabled, bPaused, IsCampaignBriefingFrozen(), bTerminal,
		bFriendly, bRetreating || bMovementRetreating, CountAliveInfantryInGroup(GroupKey),
		bOwnActive, bOtherActive, bDestinationValid);
}

bool URTSCombatSimulation::BeginGarrisonEnter(FName GroupKey)
{
	if (!Garrison.bEnabled || GroupKey.IsNone())
	{
		return false;
	}
	if (!Garrison.ReservedGroup.IsNone())
	{
		return false;
	}
	if (HasOtherAliveMemberInsideCampaignOutpost(GroupKey))
	{
		return false;
	}
	const FSquadState* Squad = FindSquad(GroupKey);
	if (!Squad || Squad->Faction != ERTSCombatFaction::Friendly || CountAliveInfantryInGroup(GroupKey) <= 0)
	{
		return false;
	}
	Garrison.ReservedGroup = GroupKey;
	Garrison.bEntering = true;
	Garrison.bGarrisoned = false;
	Garrison.UnitSlotIndex.Reset();
	Garrison.ArrivedUnits.Reset();
	Garrison.SlotUnitKeys.Init(NAME_None, Garrison.SlotLocations.Num());
	Garrison.bFriendlyPresent = false;
	Garrison.bContested = false;
	// Entering succeeds: any door-gated C/R wait is superseded; the old cover reservation is released so cover never stacks.
	CancelGroupDoorWaits(GroupKey, TEXT("garrison_enter"));
	ReleaseGroupCover(GroupKey, TEXT("garrison enter"));
	UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] enter_start group=%s center=(%.0f,%.0f,%.0f) slots=%d"),
		*GroupKey.ToString(), Garrison.Center.X, Garrison.Center.Y, Garrison.Center.Z, Garrison.SlotLocations.Num());
	return true;
}

bool URTSCombatSimulation::ReserveGarrisonSlots(FName GroupKey, const TArray<FName>& MemberKeys, TArray<FVector>& OutSlotLocations)
{
	OutSlotLocations.Reset();
	if (!Garrison.bEnabled || Garrison.ReservedGroup != GroupKey || (!Garrison.bEntering && !Garrison.bGarrisoned))
	{
		return false;
	}
	if (HasOtherAliveMemberInsideCampaignOutpost(GroupKey))
	{
		return false;
	}
	const int32 SlotCount = Garrison.SlotLocations.Num();
	if (MemberKeys.IsEmpty() || SlotCount <= 0 || Garrison.SlotUnitKeys.Num() != SlotCount)
	{
		return false;
	}
	OutSlotLocations.SetNum(MemberKeys.Num());
	struct FPendingSlot
	{
		int32 MemberIndex = INDEX_NONE;
		FName UnitKey;
		FVector From = FVector::ZeroVector;
	};
	TArray<FPendingSlot> Pending;
	for (int32 Index = 0; Index < MemberKeys.Num(); ++Index)
	{
		const FName UnitKey = MemberKeys[Index];
		const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
		if (!Units.IsValidIndex(UnitIndex) || !Units[UnitIndex].bAlive || Units[UnitIndex].GroupKey != GroupKey
			|| Units[UnitIndex].Faction != ERTSCombatFaction::Friendly || IsArmoredVehicleUnit(Units[UnitIndex]))
		{
			return false;
		}
		if (const int32* Existing = Garrison.UnitSlotIndex.Find(UnitKey))
		{
			if (Garrison.SlotLocations.IsValidIndex(*Existing) && Garrison.SlotUnitKeys.IsValidIndex(*Existing)
				&& Garrison.SlotUnitKeys[*Existing] == UnitKey)
			{
				OutSlotLocations[Index] = Garrison.SlotLocations[*Existing];
				continue;
			}
		}
		const FVector From = Units[UnitIndex].Actor.IsValid() ? Units[UnitIndex].Actor->GetActorLocation() : Units[UnitIndex].LastLocation;
		Pending.Add(FPendingSlot{Index, UnitKey, From});
	}
	// Door-side anti-blocking: members closest to the west door take the deepest free slots so the leading
	// member clears the doorway instead of parking in the nearest west slot and blocking followers.
	const FVector DoorLocation = RTSGarrison::MakeDoorLocation();
	Pending.Sort([&DoorLocation](const FPendingSlot& A, const FPendingSlot& B)
	{
		const double DA = FVector::DistSquared2D(A.From, DoorLocation);
		const double DB = FVector::DistSquared2D(B.From, DoorLocation);
		return DA == DB ? FNameLexicalLess()(A.UnitKey, B.UnitKey) : DA < DB;
	});
	for (const FPendingSlot& Entry : Pending)
	{
		int32 AssignedSlot = INDEX_NONE;
		double BestDepth = -TNumericLimits<double>::Max();
		double BestLateral = TNumericLimits<double>::Max();
		for (int32 SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
		{
			if (!Garrison.SlotUnitKeys[SlotIndex].IsNone())
			{
				continue;
			}
			const FVector& SlotLocation = Garrison.SlotLocations[SlotIndex];
			const double Depth = SlotLocation.X - DoorLocation.X;
			const double Lateral = FMath::Abs(SlotLocation.Y - Entry.From.Y);
			if (Depth > BestDepth + 1.0 || (FMath::Abs(Depth - BestDepth) <= 1.0 && Lateral < BestLateral))
			{
				BestDepth = Depth;
				BestLateral = Lateral;
				AssignedSlot = SlotIndex;
			}
		}
		if (AssignedSlot == INDEX_NONE)
		{
			return false;
		}
		Garrison.SlotUnitKeys[AssignedSlot] = Entry.UnitKey;
		Garrison.UnitSlotIndex.Add(Entry.UnitKey, AssignedSlot);
		OutSlotLocations[Entry.MemberIndex] = Garrison.SlotLocations[AssignedSlot];
	}
	return true;
}

void URTSCombatSimulation::NotifyGarrisonEnterArrived(FName GroupKey)
{
	if (!Garrison.bEnabled || Garrison.ReservedGroup != GroupKey)
	{
		return;
	}
	Garrison.bEntering = false;
	Garrison.bGarrisoned = true;
	ReleaseGroupCover(GroupKey, TEXT("garrison entered"));
	UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] entered group=%s arrived=%d reserved=%d"), *GroupKey.ToString(), CountGarrisonArrived(), Garrison.UnitSlotIndex.Num());
}

void URTSCombatSimulation::NotifyGarrisonEnterFailed(FName GroupKey)
{
	if (!Garrison.bEnabled || Garrison.ReservedGroup != GroupKey)
	{
		return;
	}
	ReleaseGarrisonGroup(GroupKey, TEXT("enter_failed_or_cancelled"));
}

void URTSCombatSimulation::NotifyGarrisonExternalOrder(FName GroupKey)
{
	// Any accepted replacement/stop order cancels door-gated C/R waits so they cannot fire later.
	CancelGroupDoorWaits(GroupKey, TEXT("external_order"));
	if (!Garrison.bEnabled || Garrison.ReservedGroup != GroupKey)
	{
		return;
	}
	ReleaseGarrisonGroup(GroupKey, TEXT("external_order"));
}

void URTSCombatSimulation::ReleaseGarrisonGroup(FName GroupKey, const TCHAR* Reason)
{
	if (Garrison.ReservedGroup != GroupKey)
	{
		return;
	}
	Garrison.ReservedGroup = NAME_None;
	Garrison.bEntering = false;
	Garrison.bGarrisoned = false;
	Garrison.UnitSlotIndex.Reset();
	Garrison.ArrivedUnits.Reset();
	Garrison.SlotUnitKeys.Init(NAME_None, Garrison.SlotLocations.Num());
	Garrison.bFriendlyPresent = false;
	Garrison.bContested = false;
	if (Garrison.CapturingSide == ERTSCaptureOwner::Friendly)
	{
		Garrison.CapturingSide = ERTSCaptureOwner::None;
		Garrison.CaptureProgressSeconds = 0.0f;
	}
	UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] released group=%s reason=%s"), *GroupKey.ToString(), Reason ? Reason : TEXT("unknown"));
}

void URTSCombatSimulation::ReleaseGarrisonForTerminal()
{
	if (!Garrison.bEnabled)
	{
		return;
	}
	if (!Garrison.ReservedGroup.IsNone() || Garrison.UnitSlotIndex.Num() > 0 || Garrison.bEntering || Garrison.bGarrisoned)
	{
		UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] terminal_release group=%s"), *Garrison.ReservedGroup.ToString());
	}
	Garrison.ReservedGroup = NAME_None;
	Garrison.bEntering = false;
	Garrison.bGarrisoned = false;
	Garrison.UnitSlotIndex.Reset();
	Garrison.ArrivedUnits.Reset();
	Garrison.SlotUnitKeys.Init(NAME_None, Garrison.SlotLocations.Num());
	Garrison.bFriendlyPresent = false;
	Garrison.bEnemyPresent = false;
	Garrison.bContested = false;
	Garrison.CapturingSide = ERTSCaptureOwner::None;
	Garrison.CaptureProgressSeconds = 0.0f;
	// Terminal freeze: drop pending open requests; the door keeps its current alpha and stops animating.
	if (!Garrison.DoorCoverWait.IsEmpty())
	{
		UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Cover phase=cancel reason=terminal waiting=%d t=%.2f"), Garrison.DoorCoverWait.Num(), ElapsedSeconds);
	}
	Garrison.DoorCoverWait.Reset();
	Garrison.DoorRequests.Reset();
	Garrison.DoorHoldSeconds = 0.0f;
}

void URTSCombatSimulation::DetachGarrisonUnit(FName UnitKey)
{
	if (const int32* SlotIndex = Garrison.UnitSlotIndex.Find(UnitKey))
	{
		if (Garrison.SlotUnitKeys.IsValidIndex(*SlotIndex) && Garrison.SlotUnitKeys[*SlotIndex] == UnitKey)
		{
			Garrison.SlotUnitKeys[*SlotIndex] = NAME_None;
		}
		Garrison.UnitSlotIndex.Remove(UnitKey);
	}
	Garrison.ArrivedUnits.Remove(UnitKey);
}

void URTSCombatSimulation::OnGarrisonUnitRemoved(FName UnitKey, const TCHAR* Reason)
{
	if (!Garrison.bEnabled || UnitKey.IsNone())
	{
		return;
	}
	const bool bBound = Garrison.UnitSlotIndex.Contains(UnitKey) || Garrison.ArrivedUnits.Contains(UnitKey);
	if (!bBound)
	{
		return;
	}
	const FName GroupKey = Garrison.ReservedGroup;
	DetachGarrisonUnit(UnitKey);
	UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] unit_removed group=%s unit=%s reason=%s remaining=%d"),
		*GroupKey.ToString(), *UnitKey.ToString(), Reason ? Reason : TEXT("unknown"), Garrison.UnitSlotIndex.Num());
	if (Garrison.ReservedGroup == GroupKey)
	{
		if ((Garrison.UnitSlotIndex.Num() == 0 && !Garrison.bEntering) || CountAliveInSquad(GroupKey) <= 0)
		{
			ReleaseGarrisonGroup(GroupKey, Reason);
		}
	}
}

bool URTSCombatSimulation::IsGarrisonUnitAtSlotNow(FName UnitKey, int32 SlotIndex) const
{
	if (!Garrison.bEnabled || UnitKey.IsNone() || !Garrison.ArrivedUnits.Contains(UnitKey))
	{
		return false;
	}
	if (!Garrison.SlotUnitKeys.IsValidIndex(SlotIndex) || Garrison.SlotUnitKeys[SlotIndex] != UnitKey
		|| !Garrison.SlotLocations.IsValidIndex(SlotIndex))
	{
		return false;
	}
	const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
	if (!Units.IsValidIndex(UnitIndex) || !Units[UnitIndex].bAlive || IsArmoredVehicleUnit(Units[UnitIndex]))
	{
		return false;
	}
	const ARTSSelectionMember* Actor = Units[UnitIndex].Actor.Get();
	if (!Actor || Actor->IsActorBeingDestroyed() || !Actor->IsCombatAlive())
	{
		return false;
	}
	return FVector::DistSquared2D(Actor->GetActorLocation(), Garrison.SlotLocations[SlotIndex]) <= FMath::Square(RTSGarrison::SlotProtectRadius);
}

bool URTSCombatSimulation::IsUnitGarrisonProtectedNow(const FUnit& Unit) const
{
	if (!Garrison.bEnabled || !Unit.bAlive || Unit.GroupKey != Garrison.ReservedGroup)
	{
		return false;
	}
	const int32* SlotIndex = Garrison.UnitSlotIndex.Find(Unit.UnitKey);
	if (!SlotIndex)
	{
		return false;
	}
	return IsGarrisonUnitAtSlotNow(Unit.UnitKey, *SlotIndex);
}

int32 URTSCombatSimulation::CountGarrisonArrived() const
{
	int32 Count = 0;
	for (const FName& UnitKey : Garrison.ArrivedUnits)
	{
		const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
		if (!Units.IsValidIndex(UnitIndex) || !Units[UnitIndex].bAlive || Units[UnitIndex].GroupKey != Garrison.ReservedGroup)
		{
			continue;
		}
		const int32* SlotIndex = Garrison.UnitSlotIndex.Find(UnitKey);
		if (SlotIndex && IsGarrisonUnitAtSlotNow(UnitKey, *SlotIndex))
		{
			++Count;
		}
	}
	return Count;
}

void URTSCombatSimulation::UpdateGarrisonStates(float Dt)
{
	if (!Garrison.bEnabled || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing || IsCampaignBriefingFrozen())
	{
		return;
	}
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	// P6 pending indoor C orders: track the exact leave Move sequence. Execute the original cover assignment once
	// only after that Move arrives, nobody remains physically inside, and no replacement or queued successor exists.
	if (!Garrison.DoorCoverWait.IsEmpty())
	{
		TArray<FName> WaitingGroups;
		Garrison.DoorCoverWait.GetKeys(WaitingGroups);
		WaitingGroups.Sort(FNameLexicalLess());
		for (const FName GroupKey : WaitingGroups)
		{
			const FGarrisonCoverWait* WaitPtr = Garrison.DoorCoverWait.Find(GroupKey);
			if (!WaitPtr)
			{
				continue;
			}
			const FName PreferredSegmentId = WaitPtr->PreferredSegmentId;
			const uint64 LeaveSequence = WaitPtr->LeaveSequence;
			const FSquadState* Squad = FindSquad(GroupKey);
			if (!Squad || CountAliveInSquad(GroupKey) <= 0)
			{
				CancelCoverDoorWait(GroupKey, TEXT("no_members"));
				continue;
			}
			if (Squad->bRetreatDoorPending || Squad->bRetreating || (Movement && Movement->IsRetreating(GroupKey)))
			{
				CancelCoverDoorWait(GroupKey, TEXT("retreat"));
				continue;
			}
			if (!Movement)
			{
				CancelCoverDoorWait(GroupKey, TEXT("no_movement"));
				continue;
			}
			FRTSSquadQueueSnapshot Queue;
			if (!Movement->TryGetQueueSnapshot(GroupKey, Queue) || !Queue.bValid)
			{
				CancelCoverDoorWait(GroupKey, TEXT("no_group"));
				continue;
			}
			if (!Queue.Pending.IsEmpty())
			{
				CancelCoverDoorWait(GroupKey, TEXT("queued_successor"));
				continue;
			}
			const bool bInside = IsCampaignOutpostDoorActive() && HasAliveMemberInsideCampaignOutpost(GroupKey);
			if (Queue.bHasActive)
			{
				if (Queue.Active.Sequence != LeaveSequence)
				{
					CancelCoverDoorWait(GroupKey, TEXT("replaced"));
					continue;
				}
				if (bInside)
				{
					RequestCampaignOutpostDoor(RTSGarrison::MakeDoorRequester(TEXT("Cover"), GroupKey));
				}
				continue;
			}
			ERTSSquadOrderResult LeaveResult = ERTSSquadOrderResult::StaleSequence;
			bool bFoundLeaveResult = false;
			const TArray<FRTSSquadFeedback> Feedback = Movement->GetRecentFeedback();
			for (int32 Index = Feedback.Num() - 1; Index >= 0; --Index)
			{
				const FRTSSquadFeedback& Entry = Feedback[Index];
				if (Entry.Group != GroupKey || Entry.Sequence != LeaveSequence)
				{
					continue;
				}
				if (Entry.Result == ERTSSquadOrderResult::Accepted || Entry.Result == ERTSSquadOrderResult::Queued
					|| Entry.Result == ERTSSquadOrderResult::Protected)
				{
					continue;
				}
				LeaveResult = Entry.Result;
				bFoundLeaveResult = true;
				break;
			}
			if (!bFoundLeaveResult)
			{
				CancelCoverDoorWait(GroupKey, TEXT("leave_missing"));
				continue;
			}
			if (LeaveResult != ERTSSquadOrderResult::Arrived)
			{
				CancelCoverDoorWait(GroupKey, TEXT("leave_failed"));
				continue;
			}
			if (bInside)
			{
				CancelCoverDoorWait(GroupKey, TEXT("still_inside"));
				continue;
			}
			Garrison.DoorCoverWait.Remove(GroupKey);
			const bool bAssigned = AssignCoverForGroupInternal(GroupKey, PreferredSegmentId, false);
			UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Cover phase=proceed group=%s preferred=%s seq=%llu assigned=%d inside=%d door=%s alpha=%.2f t=%.2f"),
				*GroupKey.ToString(), PreferredSegmentId.IsNone() ? TEXT("auto") : *PreferredSegmentId.ToString(),
				static_cast<unsigned long long>(LeaveSequence), bAssigned ? 1 : 0,
				bInside ? 1 : 0, RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, ElapsedSeconds);
		}
	}
	if (!Garrison.ReservedGroup.IsNone())
	{
		TMap<FName, FRTSSquadMemberState> MemberStates;
		if (Movement)
		{
			for (const FRTSSquadMemberState& State : Movement->GetMembers(Garrison.ReservedGroup))
			{
				MemberStates.Add(State.Key, State);
			}
		}
		TArray<FName> BoundUnits;
		Garrison.UnitSlotIndex.GetKeys(BoundUnits);
		BoundUnits.Sort(FNameLexicalLess());
		for (const FName& UnitKey : BoundUnits)
		{
			const int32* SlotIndexPtr = Garrison.UnitSlotIndex.Find(UnitKey);
			if (!SlotIndexPtr || !Garrison.SlotLocations.IsValidIndex(*SlotIndexPtr))
			{
				DetachGarrisonUnit(UnitKey);
				continue;
			}
			const int32 SlotIndex = *SlotIndexPtr;
			const FVector& SlotLocation = Garrison.SlotLocations[SlotIndex];
			const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
			if (!Units.IsValidIndex(UnitIndex) || !Units[UnitIndex].bAlive
				|| Units[UnitIndex].GroupKey != Garrison.ReservedGroup || Units[UnitIndex].Faction != ERTSCombatFaction::Friendly
				|| IsArmoredVehicleUnit(Units[UnitIndex]))
			{
				DetachGarrisonUnit(UnitKey);
				continue;
			}
			const ARTSSelectionMember* Actor = Units[UnitIndex].Actor.Get();
			const bool bActorOk = Actor && !Actor->IsActorBeingDestroyed() && Actor->IsCombatAlive();
			const FVector Location = Actor ? Actor->GetActorLocation() : Units[UnitIndex].LastLocation;
			const double DistSq = bActorOk ? FVector::DistSquared2D(Location, SlotLocation) : TNumericLimits<double>::Max();
			const FRTSSquadMemberState* MemberState = MemberStates.Find(UnitKey);
			const bool bMemberSlotMatches = MemberState && MemberState->bArrived && MemberState->Slot.IsSet()
				&& FVector::DistSquared2D(*MemberState->Slot, SlotLocation) <= FMath::Square(8.0);
			const bool bWasArrived = Garrison.ArrivedUnits.Contains(UnitKey);
			if (bWasArrived)
			{
				if (!bActorOk || !bMemberSlotMatches || DistSq > FMath::Square(RTSGarrison::SlotLeaveRadius))
				{
					Garrison.ArrivedUnits.Remove(UnitKey);
					DetachGarrisonUnit(UnitKey);
					UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] left_slot group=%s unit=%s slot=%d"), *Garrison.ReservedGroup.ToString(), *UnitKey.ToString(), SlotIndex);
				}
			}
			else if (bActorOk && bMemberSlotMatches && DistSq <= FMath::Square(RTSGarrison::SlotArrivalRadius))
			{
				Garrison.ArrivedUnits.Add(UnitKey);
				UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] at_slot group=%s unit=%s slot=%d loc=(%.0f,%.0f,%.0f)"),
					*Garrison.ReservedGroup.ToString(), *UnitKey.ToString(), SlotIndex, Location.X, Location.Y, Location.Z);
			}
		}
		if (Garrison.UnitSlotIndex.Num() == 0 && !Garrison.bEntering && !Garrison.ReservedGroup.IsNone())
		{
			ReleaseGarrisonGroup(Garrison.ReservedGroup, TEXT("all_units_left"));
		}
	}
	bool bFriendlyPresent = false;
	if (!Garrison.ReservedGroup.IsNone())
	{
		for (const FName& UnitKey : Garrison.ArrivedUnits)
		{
			const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
			if (Units.IsValidIndex(UnitIndex) && Units[UnitIndex].bAlive && Units[UnitIndex].GroupKey == Garrison.ReservedGroup)
			{
				const int32* SlotIndex = Garrison.UnitSlotIndex.Find(UnitKey);
				if (SlotIndex && IsGarrisonUnitAtSlotNow(UnitKey, *SlotIndex))
				{
					bFriendlyPresent = true;
					break;
				}
			}
		}
	}
	bool bEnemyPresent = false;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.Faction != ERTSCombatFaction::Enemy || IsSquadExcludedFromCapture(Unit.GroupKey) || IsArmoredVehicleUnit(Unit))
		{
			continue;
		}
		const ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (!Actor || Actor->IsActorBeingDestroyed())
		{
			continue;
		}
		const FVector Location = Actor->GetActorLocation();
		if (FMath::Abs(Location.X - Garrison.Center.X) <= Garrison.HalfWidth
			&& FMath::Abs(Location.Y - Garrison.Center.Y) <= Garrison.HalfHeight)
		{
			bEnemyPresent = true;
			break;
		}
	}
	FRTSGarrisonCaptureState Capture;
	Capture.Owner = Garrison.Owner;
	Capture.CapturingSide = Garrison.CapturingSide;
	Capture.ProgressSeconds = Garrison.CaptureProgressSeconds;
	const ERTSCaptureOwner PreviousOwner = Capture.Owner;
	RTSGarrison::AdvanceCapture(Capture, Dt, bFriendlyPresent, bEnemyPresent);
	Garrison.Owner = Capture.Owner;
	Garrison.CapturingSide = Capture.CapturingSide;
	Garrison.CaptureProgressSeconds = Capture.ProgressSeconds;
	Garrison.bFriendlyPresent = Capture.bFriendlyPresent;
	Garrison.bEnemyPresent = Capture.bEnemyPresent;
	Garrison.bContested = Capture.bContested;
	if (PreviousOwner != Capture.Owner)
	{
		UE_LOG(LogTemp, Display, TEXT("[RTSGarrison] owner_changed %s -> %s progress=%.2f friendly=%d enemy=%d"),
			RTSCaptureRules::OwnerLabel(PreviousOwner), RTSCaptureRules::OwnerLabel(Capture.Owner),
			Capture.ProgressSeconds, Capture.bFriendlyPresent ? 1 : 0, Capture.bEnemyPresent ? 1 : 0);
	}
}

bool URTSCombatSimulation::ToggleGarrison(FName GroupKey, FString& OutNotice)
{
	OutNotice.Reset();
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	if (!World || !Movement || !Garrison.bEnabled)
	{
		OutNotice = TEXT("前哨站未启用");
		return false;
	}
	if (World->IsPaused())
	{
		OutNotice = TEXT("已暂停 · 无法进驻或撤离");
		return false;
	}
	if (IsCampaignBriefingFrozen())
	{
		OutNotice = TEXT("简报阶段 · 无法进驻或撤离");
		return false;
	}
	if (!bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		OutNotice = TEXT("战斗已结束 · 无法进驻或撤离");
		return false;
	}
	const FSquadState* Squad = FindSquad(GroupKey);
	if (!Squad || Squad->Faction != ERTSCombatFaction::Friendly)
	{
		OutNotice = TEXT("仅蓝方队伍可进驻前哨站");
		return false;
	}
	if (Squad->bRetreating || Squad->RetreatPhase != ERTSCombatRetreatPhase::None || Squad->bRetreatDoorPending || Movement->IsRetreating(GroupKey))
	{
		OutNotice = TEXT("队伍正在撤退 · 无法进驻或撤离");
		return false;
	}
	if (CountAliveInfantryInGroup(GroupKey) <= 0)
	{
		OutNotice = TEXT("队伍已无存活步兵（车辆不能进驻前哨站）");
		return false;
	}
	// B supersedes a waiting C order even when the leave/enter order itself is later rejected.
	CancelCoverDoorWait(GroupKey, TEXT("garrison_toggle"));
	const bool bOwnReserved = Garrison.ReservedGroup == GroupKey;
	if (bOwnReserved)
	{
		const bool bWasGarrisoned = Garrison.bGarrisoned;
		FRTSSquadOrder LeaveOrder;
		LeaveOrder.Type = ERTSSquadOrderType::Move;
		LeaveOrder.Source = ERTSSquadOrderSource::Player;
		LeaveOrder.Destination = Garrison.ExitLocation;
		LeaveOrder.Formation = ERTSFormation::Compact;
		const FRTSSquadFeedback Feedback = Movement->SubmitOrder(GroupKey, LeaveOrder);
		if (Feedback.Result == ERTSSquadOrderResult::Accepted)
		{
			// Accepted leave order: release the garrison reservation and protection only after acceptance.
			ReleaseGarrisonGroup(GroupKey, TEXT("toggle_leave"));
			OutNotice = bWasGarrisoned ? TEXT("已离开前哨站 · 撤往西侧集合点") : TEXT("已取消进驻 · 撤往西侧集合点");
			return true;
		}
		OutNotice = FString::Printf(TEXT("撤离命令被拒绝（%s）· 保持原状态"), *FString(SquadOrderResultName(Feedback.Result)));
		return false;
	}
	if (!Garrison.ReservedGroup.IsNone())
	{
		OutNotice = TEXT("另一支队伍已在进驻或驻扎前哨站");
		return false;
	}
	FRTSSquadOrder EnterOrder;
	EnterOrder.Type = ERTSSquadOrderType::EnterBuilding;
	EnterOrder.Source = ERTSSquadOrderSource::Player;
	EnterOrder.Destination = Garrison.Center;
	EnterOrder.Formation = ERTSFormation::Compact;
	const FRTSSquadFeedback Feedback = Movement->SubmitOrder(GroupKey, EnterOrder);
	if (Feedback.Result == ERTSSquadOrderResult::Accepted)
	{
		OutNotice = TEXT("已下达进驻前哨站命令");
		return true;
	}
	OutNotice = FString::Printf(TEXT("进驻被拒绝（%s）"), *FString(SquadOrderResultName(Feedback.Result)));
	return false;
}

FRTSGarrisonSnapshot URTSCombatSimulation::GetGarrisonSnapshot() const
{
	FRTSGarrisonSnapshot Snapshot;
	Snapshot.bEnabled = Garrison.bEnabled;
	const UWorld* World = GetWorld();
	Snapshot.bFrozen = (World && World->IsPaused()) || IsCampaignBriefingFrozen() || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing;
	Snapshot.bEntering = Garrison.bEntering;
	Snapshot.bGarrisoned = Garrison.bGarrisoned;
	Snapshot.Center = Garrison.Center;
	Snapshot.HalfWidth = Garrison.HalfWidth;
	Snapshot.HalfHeight = Garrison.HalfHeight;
	Snapshot.ExitLocation = Garrison.ExitLocation;
	Snapshot.Capacity = Garrison.SlotLocations.Num();
	Snapshot.CaptureGoalSeconds = RTSGarrison::CaptureGoalSeconds;
	Snapshot.Owner = Garrison.Owner;
	Snapshot.CapturingSide = Garrison.CapturingSide;
	Snapshot.CaptureProgressSeconds = FMath::Clamp(Garrison.CaptureProgressSeconds, 0.0f, RTSGarrison::CaptureGoalSeconds);
	Snapshot.bFriendlyPresent = Garrison.bFriendlyPresent;
	Snapshot.bEnemyPresent = Garrison.bEnemyPresent;
	Snapshot.bContested = Garrison.bContested;
	const bool bHasReservation = !Garrison.ReservedGroup.IsNone();
	Snapshot.bReserved = bHasReservation;
	bool bReservedByFriendly = false;
	bool bReservedByEnemy = false;
	if (bHasReservation)
	{
		const FSquadState* Squad = FindSquad(Garrison.ReservedGroup);
		bReservedByFriendly = Squad && Squad->Faction == ERTSCombatFaction::Friendly;
		bReservedByEnemy = Squad && Squad->Faction == ERTSCombatFaction::Enemy;
		// Never expose enemy reservation identity to HUD.
		Snapshot.ReservedGroup = bReservedByFriendly ? Garrison.ReservedGroup : NAME_None;
		Snapshot.bReservedByEnemy = bReservedByEnemy;
	}
	Snapshot.SlotLocations = Garrison.SlotLocations;
	for (int32 SlotIndex = 0; SlotIndex < Garrison.SlotLocations.Num(); ++SlotIndex)
	{
		FRTSGarrisonSlotSnapshot Slot;
		Slot.SlotIndex = SlotIndex;
		Slot.Location = Garrison.SlotLocations[SlotIndex];
		if (Garrison.SlotUnitKeys.IsValidIndex(SlotIndex) && !Garrison.SlotUnitKeys[SlotIndex].IsNone())
		{
			const FName UnitKey = Garrison.SlotUnitKeys[SlotIndex];
			Slot.bReserved = true;
			++Snapshot.ReservedCount;
			if (bReservedByFriendly)
			{
				Slot.bReservedByFriendly = true;
				Slot.ReservedGroup = Garrison.ReservedGroup;
				Slot.UnitKey = UnitKey;
				const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
				const bool bAliveFriendly = Units.IsValidIndex(UnitIndex) && Units[UnitIndex].bAlive
					&& !IsArmoredVehicleUnit(Units[UnitIndex])
					&& Units[UnitIndex].Faction == ERTSCombatFaction::Friendly && Units[UnitIndex].GroupKey == Garrison.ReservedGroup;
				Slot.bUnitArrived = bAliveFriendly && IsGarrisonUnitAtSlotNow(UnitKey, SlotIndex);
				Slot.bProtected = Slot.bUnitArrived;
				if (Slot.bUnitArrived)
				{
					++Snapshot.ArrivedCount;
				}
			}
			else if (bReservedByEnemy)
			{
				Slot.bReservedByEnemy = true;
				Slot.ReservedGroup = NAME_None;
				Slot.UnitKey = NAME_None;
			}
		}
		Snapshot.Slots.Add(Slot);
	}
	return Snapshot;
}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
static void RunRTSGarrisonProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSGarrisonProbe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSGarrisonProbe")));
	};

	// 1. Pure geometry: center, half extents, six fixed slots, exit point.
	{
		TArray<FVector> Slots;
		RTSGarrison::BuildSlots(Slots);
		const FVector Center = RTSGarrison::MakeCenter();
		const FVector Exit = RTSGarrison::MakeExit();
		bool bGeometry = Slots.Num() == 6 && Center.Equals(FVector(-200.0, -2450.0, 2.0), 0.01)
			&& Exit.Equals(FVector(-1650.0, -2500.0, 2.0), 0.01)
			&& RTSGarrison::HalfWidth == 650.0f && RTSGarrison::HalfHeight == 500.0f;
		bool bAllSlotsInside = true;
		for (const FVector& Slot : Slots)
		{
			if (FMath::Abs(Slot.X - Center.X) > RTSGarrison::HalfWidth - 1.0f
				|| FMath::Abs(Slot.Y - Center.Y) > RTSGarrison::HalfHeight - 1.0f
				|| !FMath::IsNearlyEqual(Slot.Z, Center.Z, 0.01))
			{
				bAllSlotsInside = false;
			}
			const double DX = Slot.X - Center.X;
			const double DY = Slot.Y - Center.Y;
			if (!(FMath::IsNearlyEqual(FMath::Abs(DX), 390.0, 0.1) || FMath::IsNearlyEqual(DX, 0.0, 0.1))
				|| !FMath::IsNearlyEqual(FMath::Abs(DY), 195.0, 0.1))
			{
				bAllSlotsInside = false;
			}
		}
		bGeometry = bGeometry && bAllSlotsInside;
		Expect(TEXT("pure_geometry"), bGeometry,
			FString::Printf(TEXT("center=(%.0f,%.0f,%.0f) half=(%.0f,%.0f) slots=%d exit=(%.0f,%.0f,%.0f)"),
				Center.X, Center.Y, Center.Z, RTSGarrison::HalfWidth, RTSGarrison::HalfHeight, Slots.Num(), Exit.X, Exit.Y, Exit.Z));
	}

	// 2. Pure request rules (shared with live validation).
	{
		using EReq = ERTSGarrisonRequestResult;
		const bool bRules =
			RTSGarrison::EvaluateRequest(false, false, false, false, true, false, 6, false, false, true) == EReq::Disabled
			&& RTSGarrison::EvaluateRequest(true, true, false, false, true, false, 6, false, false, true) == EReq::Paused
			&& RTSGarrison::EvaluateRequest(true, false, true, false, true, false, 6, false, false, true) == EReq::Briefing
			&& RTSGarrison::EvaluateRequest(true, false, false, true, true, false, 6, false, false, true) == EReq::Terminal
			&& RTSGarrison::EvaluateRequest(true, false, false, false, false, false, 6, false, false, true) == EReq::NotFriendly
			&& RTSGarrison::EvaluateRequest(true, false, false, false, true, true, 6, false, false, true) == EReq::Retreating
			&& RTSGarrison::EvaluateRequest(true, false, false, false, true, false, 0, false, false, true) == EReq::Empty
			&& RTSGarrison::EvaluateRequest(true, false, false, false, true, false, 6, false, false, false) == EReq::InvalidDestination
			&& RTSGarrison::EvaluateRequest(true, false, false, false, true, false, 6, true, false, true) == EReq::AlreadyInside
			&& RTSGarrison::EvaluateRequest(true, false, false, false, true, false, 6, false, true, true) == EReq::OccupiedByOther
			&& RTSGarrison::EvaluateRequest(true, false, false, false, true, false, 1, false, false, true) == EReq::Ok;
		Expect(TEXT("pure_request_rules"), bRules, TEXT("disabled/paused/briefing/terminal/faction/retreat/empty/destination/own/other/ok(understrength=1)"));
	}

	// 3. Pure capture rules: 3s uncontested, leave interrupts and keeps owner, contested freezes, enemy counter-capture.
	{
		bool bCaptureOk = true;
		FString Detail;
		// Blue capture: 29 ticks not enough, 30th tick reaches 3.0s.
		FRTSGarrisonCaptureState Blue;
		for (int32 Tick = 0; Tick < 29; ++Tick) { RTSGarrison::AdvanceCapture(Blue, 0.1f, true, false); }
		const bool bBefore3s = Blue.Owner == ERTSCaptureOwner::None && FMath::IsNearlyEqual(Blue.ProgressSeconds, 2.9f, 0.02f);
		RTSGarrison::AdvanceCapture(Blue, 0.1f, true, false);
		const bool bAt3s = Blue.Owner == ERTSCaptureOwner::Friendly && FMath::IsNearlyEqual(Blue.ProgressSeconds, 3.0f, 0.02f);
		// Leave: progress resets, owner retained.
		RTSGarrison::AdvanceCapture(Blue, 0.1f, false, false);
		const bool bLeave = Blue.Owner == ERTSCaptureOwner::Friendly && Blue.CapturingSide == ERTSCaptureOwner::None && Blue.ProgressSeconds <= 0.001f;
		// Contested freeze: friendly 1.0s progress, both present 5s -> progress unchanged and owner unchanged.
		FRTSGarrisonCaptureState Contested;
		for (int32 Tick = 0; Tick < 10; ++Tick) { RTSGarrison::AdvanceCapture(Contested, 0.1f, true, false); }
		const float ProgressBeforeContest = Contested.ProgressSeconds;
		for (int32 Tick = 0; Tick < 50; ++Tick) { RTSGarrison::AdvanceCapture(Contested, 0.1f, true, true); }
		const bool bContestFrozen = Contested.bContested && Contested.Owner == ERTSCaptureOwner::None
			&& FMath::IsNearlyEqual(Contested.ProgressSeconds, ProgressBeforeContest, 0.02f);
		// Paused / frozen dt does not advance.
		RTSGarrison::AdvanceCapture(Contested, 0.0f, true, false);
		const bool bZeroDtFreezes = FMath::IsNearlyEqual(Contested.ProgressSeconds, ProgressBeforeContest, 0.02f);
		for (int32 Tick = 0; Tick < 20; ++Tick) { RTSGarrison::AdvanceCapture(Contested, 0.1f, true, false); }
		const bool bBlueCompletes = Contested.Owner == ERTSCaptureOwner::Friendly;
		// Red counter-capture from empty, then blue recaptures.
		FRTSGarrisonCaptureState Red;
		for (int32 Tick = 0; Tick < 30; ++Tick) { RTSGarrison::AdvanceCapture(Red, 0.1f, false, true); }
		const bool bRedCapture = Red.Owner == ERTSCaptureOwner::Enemy && FMath::IsNearlyEqual(Red.ProgressSeconds, 3.0f, 0.02f);
		for (int32 Tick = 0; Tick < 30; ++Tick) { RTSGarrison::AdvanceCapture(Red, 0.1f, true, false); }
		const bool bBlueRecapture = Red.Owner == ERTSCaptureOwner::Friendly;
		bCaptureOk = bBefore3s && bAt3s && bLeave && bContestFrozen && bZeroDtFreezes && bBlueCompletes && bRedCapture && bBlueRecapture;
		Detail = FString::Printf(TEXT("blueBefore3s=%d blueAt3s=%d leaveResetsKeepsOwner=%d contestedFreezes=%d zeroDtFreezes=%d blueCompletes=%d redCapture=%d blueRecapture=%d"),
			bBefore3s ? 1 : 0, bAt3s ? 1 : 0, bLeave ? 1 : 0, bContestFrozen ? 1 : 0, bZeroDtFreezes ? 1 : 0,
			bBlueCompletes ? 1 : 0, bRedCapture ? 1 : 0, bBlueRecapture ? 1 : 0);
		Expect(TEXT("pure_capture_rules"), bCaptureOk, Detail);
	}

	// 4. Read-only live snapshot audit and status line (never mutates the match).
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bLiveOk = false;
		FString Detail = TEXT("no simulation");
		FRTSGarrisonSnapshot Snapshot;
		if (Simulation)
		{
			Snapshot = Simulation->GetGarrisonSnapshot();
			TArray<FVector> ExpectedSlots;
			RTSGarrison::BuildSlots(ExpectedSlots);
			const bool bGeometryOk = Snapshot.Capacity == 6 && Snapshot.SlotLocations.Num() == 6
				&& Snapshot.Slots.Num() == Snapshot.Capacity
				&& Snapshot.Center.Equals(RTSGarrison::MakeCenter(), 0.01)
				&& Snapshot.ExitLocation.Equals(RTSGarrison::MakeExit(), 0.01);
			bool bSlotsOk = bGeometryOk;
			int32 ReservedFromSlots = 0;
			int32 ArrivedFromSlots = 0;
			for (int32 Index = 0; Index < Snapshot.Slots.Num(); ++Index)
			{
				const FRTSGarrisonSlotSnapshot& Slot = Snapshot.Slots[Index];
				if (Slot.SlotIndex != Index || !Slot.Location.Equals(ExpectedSlots[Index], 0.01))
				{
					bSlotsOk = false;
				}
				if (Slot.bReserved) { ++ReservedFromSlots; }
				if (Slot.bUnitArrived) { ++ArrivedFromSlots; }
				if (Slot.bProtected && !Slot.bUnitArrived) { bSlotsOk = false; }
				if (!Slot.bReservedByFriendly && !Slot.UnitKey.IsNone()) { bSlotsOk = false; }
			}
			const bool bCountsOk = ReservedFromSlots == Snapshot.ReservedCount && ArrivedFromSlots == Snapshot.ArrivedCount
				&& Snapshot.ArrivedCount <= Snapshot.ReservedCount && Snapshot.ReservedCount <= Snapshot.Capacity;
			const bool bProgressOk = Snapshot.CaptureProgressSeconds >= 0.0f
				&& Snapshot.CaptureProgressSeconds <= Snapshot.CaptureGoalSeconds + 0.001f
				&& !(Snapshot.bContested && Snapshot.bFriendlyPresent == false);
			const bool bEnabledExpected = Simulation->IsCampaignModeEnabled()
				&& World && World->GetOutermost()
				&& UWorld::RemovePIEPrefix(World->GetOutermost()->GetName()) == TEXT("/Game/Maps/Test_Combat");
			const bool bEnabledOk = Snapshot.bEnabled == bEnabledExpected;
			const bool bFrozenExpected = (World && World->IsPaused()) || Simulation->IsCampaignBriefingFrozen()
				|| !Simulation->IsScenarioStarted() || Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing;
			const bool bFrozenOk = Snapshot.bFrozen == bFrozenExpected;
			bLiveOk = bGeometryOk && bSlotsOk && bCountsOk && bProgressOk && bEnabledOk && bFrozenOk;
			Detail = FString::Printf(TEXT("enabled=%d expected=%d frozen=%d expectedFrozen=%d reserved=%d/%d arrived=%d/%d progress=%.2f/%.1f owner=%s capturing=%s friendlyIn=%d enemyIn=%d contested=%d"),
				Snapshot.bEnabled ? 1 : 0, bEnabledExpected ? 1 : 0, Snapshot.bFrozen ? 1 : 0, bFrozenExpected ? 1 : 0,
				Snapshot.ReservedCount, Snapshot.Capacity, Snapshot.ArrivedCount, Snapshot.ReservedCount,
				Snapshot.CaptureProgressSeconds, Snapshot.CaptureGoalSeconds,
				RTSCaptureRules::OwnerLabel(Snapshot.Owner), RTSCaptureRules::OwnerLabel(Snapshot.CapturingSide),
				Snapshot.bFriendlyPresent ? 1 : 0, Snapshot.bEnemyPresent ? 1 : 0, Snapshot.bContested ? 1 : 0);
		}
		Expect(TEXT("live_readonly_invariants"), bLiveOk, Detail);
		if (Simulation)
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(
				TEXT("[RTSGarrisonProbe] live enabled=%d frozen=%d entering=%d garrisoned=%d center=(%.0f,%.0f,%.0f) half=(%.0f,%.0f) exit=(%.0f,%.0f,%.0f) reservedGroup=%s reserved=%d arrived=%d capacity=%d progress=%.2f/%.1f owner=%s capturing=%s friendlyIn=%d enemyIn=%d contested=%d"),
				Snapshot.bEnabled ? 1 : 0, Snapshot.bFrozen ? 1 : 0, Snapshot.bEntering ? 1 : 0, Snapshot.bGarrisoned ? 1 : 0,
				Snapshot.Center.X, Snapshot.Center.Y, Snapshot.Center.Z, Snapshot.HalfWidth, Snapshot.HalfHeight,
				Snapshot.ExitLocation.X, Snapshot.ExitLocation.Y, Snapshot.ExitLocation.Z,
				*Snapshot.ReservedGroup.ToString(), Snapshot.ReservedCount, Snapshot.ArrivedCount, Snapshot.Capacity,
				Snapshot.CaptureProgressSeconds, Snapshot.CaptureGoalSeconds,
				RTSCaptureRules::OwnerLabel(Snapshot.Owner), RTSCaptureRules::OwnerLabel(Snapshot.CapturingSide),
				Snapshot.bFriendlyPresent ? 1 : 0, Snapshot.bEnemyPresent ? 1 : 0, Snapshot.bContested ? 1 : 0),
				true, true, FLinearColor(0.45f, 0.9f, 1.0f), 8.0f, FName(TEXT("RTSGarrisonProbe")));
			for (const FRTSGarrisonSlotSnapshot& Slot : Snapshot.Slots)
			{
				UKismetSystemLibrary::PrintString(World, FString::Printf(
					TEXT("[RTSGarrisonProbe] slot=%d loc=(%.0f,%.0f,%.0f) reserved=%d friendly=%d group=%s unit=%s arrived=%d protected=%d"),
					Slot.SlotIndex, Slot.Location.X, Slot.Location.Y, Slot.Location.Z,
					Slot.bReserved ? 1 : 0, Slot.bReservedByFriendly ? 1 : 0, *Slot.ReservedGroup.ToString(), *Slot.UnitKey.ToString(),
					Slot.bUnitArrived ? 1 : 0, Slot.bProtected ? 1 : 0),
					true, true, FLinearColor(0.55f, 0.85f, 1.0f), 8.0f, FName(TEXT("RTSGarrisonProbe")));
			}
			for (const FRTSGarrisonSlotSnapshot& Slot : Snapshot.Slots)
			{
				if (!Slot.bReservedByFriendly || Slot.UnitKey.IsNone())
				{
					continue;
				}
				ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
				FName UnitGroup = NAME_None;
				bool bAlive = false;
				FVector Location = FVector::ZeroVector;
				const bool bFound = Simulation->GetUnitInfo(Slot.UnitKey, Faction, UnitGroup, bAlive, Location);
				UKismetSystemLibrary::PrintString(World, FString::Printf(
					TEXT("[RTSGarrisonProbe] unit=%s group=%s found=%d alive=%d loc=(%.0f,%.0f,%.0f) slot=%d arrived=%d protected=%d"),
					*Slot.UnitKey.ToString(), *UnitGroup.ToString(), bFound ? 1 : 0, bAlive ? 1 : 0,
					Location.X, Location.Y, Location.Z, Slot.SlotIndex, Slot.bUnitArrived ? 1 : 0, Slot.bProtected ? 1 : 0),
					true, true, FLinearColor(0.55f, 0.85f, 1.0f), 8.0f, FName(TEXT("RTSGarrisonProbe")));
			}
		}
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSGarrisonProbe] %s %d/%d checks (pure garrison rules + read-only live audit; live match untouched)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSGarrisonProbe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSGarrisonProbe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSGarrisonProbeCommand(
	TEXT("RTS.GarrisonProbe"),
	TEXT("Run non-shipping pure building garrison acceptance probe (shared rules + read-only live snapshot/units)"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSGarrisonProbeCommand));
#endif
