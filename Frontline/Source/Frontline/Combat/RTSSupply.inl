// P7 supply / replacement / reinforcement implementation fragment, included by RTSCombatSimulation.cpp.
// Plain C++ state only: no reflection, no replication, per-match state owned by URTSCombatSimulation.

namespace RTSSupply
{
	// Centralized P7 tuning constants (adjust here only).
	constexpr int32 InitialBalance = 10;
	constexpr int32 MaxBalance = 100;
	constexpr int32 IncomePerSecond = 2;
	constexpr int32 ReplacementCost = 10;
	constexpr int32 ReinforcementCost = 30;
	constexpr int32 ReplacementUnits = 1;
	constexpr int32 ReinforcementUnits = 3;
	constexpr int32 OriginalRosterCap = 6;
	constexpr int32 ReinforcementRosterCap = 3;
	constexpr float AssemblyRadiusCm = 1500.0f;
	constexpr float IncomeLogIntervalSeconds = 5.0f;
	constexpr double SpawnSpacingCm = 290.0;
	constexpr double SpawnMaxDistanceFromExitCm = 1100.0;
	constexpr double SpawnWestClearanceCm = 100.0;
	constexpr double SpawnCapsuleSphereRadius = 170.0;
	constexpr double SpawnCapsuleProbeHeight = 180.0;
	constexpr double SpawnGroundMinZ = -50.0;
	constexpr double SpawnGroundMaxZ = 20.0;
	constexpr double SpawnZoneMarginCm = 150.0;
	constexpr double OutpostAvoidMarginCm = 120.0;

	// Pure roster rule: a purchase must fit the live roster without exceeding its cap.
	inline bool HasRosterRoomForPurchase(int32 AliveCount, int32 PurchaseCount, int32 RosterCap)
	{
		if (AliveCount < 0 || PurchaseCount <= 0 || RosterCap <= 0)
		{
			return false;
		}
		return AliveCount + PurchaseCount <= RosterCap;
	}

	// Pure dynamic friendly roster cap: initial G1+G3 (12) plus the one-time G4 reinforcement (3).
	inline int32 ComputeFriendlyRosterCap(bool bHasG1, bool bHasG3, bool bHasG4, bool bReinforcementUsed)
	{
		int32 Total = 0;
		if (bHasG1) { Total += OriginalRosterCap; }
		if (bHasG3) { Total += OriginalRosterCap; }
		if (bHasG4 && bReinforcementUsed) { Total += ReinforcementRosterCap; }
		return Total;
	}

	inline FName ReinforcementGroup()
	{
		return FName(TEXT("P02_Combat_G4"));
	}

	struct FGroupRule
	{
		FName GroupKey = NAME_None;
		const TCHAR* UnitPrefix = TEXT("");
		int32 RosterCap = 0;
		int32 ReplacementCost = 0;
		bool bReplacementAllowed = false;
	};

	inline bool FindGroupRule(FName GroupKey, FGroupRule& OutRule)
	{
		if (GroupKey == FName(TEXT("P02_Combat_G1")))
		{
			OutRule = { GroupKey, TEXT("P02_G1"), OriginalRosterCap, ReplacementCost, true };
			return true;
		}
		if (GroupKey == FName(TEXT("P02_Combat_G3")))
		{
			OutRule = { GroupKey, TEXT("P02_G3"), OriginalRosterCap, ReplacementCost, true };
			return true;
		}
		if (GroupKey == ReinforcementGroup())
		{
			OutRule = { GroupKey, TEXT("P02_G4"), ReinforcementRosterCap, ReplacementCost, true };
			return true;
		}
		return false;
	}

	struct FRequestContext
	{
		bool bEnabled = true;
		bool bPaused = false;
		bool bBriefing = false;
		bool bBuffer = false;
		bool bTerminal = false;
		bool bFriendlyHoldsB = true;
		bool bContested = false;
		bool bEnemyPresent = false;
		int32 Balance = 0;
		bool bGroupValid = true;
		bool bGroupFriendly = true;
		bool bReplacementAllowed = true;
		bool bGroupPresent = true;
		int32 AliveCount = 5;
		int32 RosterCap = OriginalRosterCap;
		bool bBusy = false;
		bool bInAssemblyArea = true;
		bool bReinforcementUsed = false;
	};

	inline ERTSSupplyRequestResult EvaluateRequest(const FRequestContext& C, bool bReinforcement)
	{
		if (!C.bEnabled) { return ERTSSupplyRequestResult::Disabled; }
		if (C.bPaused) { return ERTSSupplyRequestResult::Paused; }
		if (C.bBriefing) { return ERTSSupplyRequestResult::Briefing; }
		if (C.bBuffer) { return ERTSSupplyRequestResult::Buffer; }
		if (C.bTerminal) { return ERTSSupplyRequestResult::Terminal; }
		if (!C.bFriendlyHoldsB) { return ERTSSupplyRequestResult::NotHoldingB; }
		if (C.bContested || C.bEnemyPresent) { return ERTSSupplyRequestResult::Contested; }
		const int32 Cost = bReinforcement ? ReinforcementCost : ReplacementCost;
		const int32 PurchaseCount = bReinforcement ? ReinforcementUnits : ReplacementUnits;
		if (!bReinforcement)
		{
			if (!C.bGroupValid) { return ERTSSupplyRequestResult::InvalidGroup; }
			if (!C.bGroupFriendly) { return ERTSSupplyRequestResult::NotFriendlyGroup; }
			if (!C.bReplacementAllowed) { return ERTSSupplyRequestResult::InvalidGroup; }
			if (!C.bGroupPresent || C.AliveCount <= 0) { return ERTSSupplyRequestResult::NoMembers; }
			if (!HasRosterRoomForPurchase(C.AliveCount, PurchaseCount, C.RosterCap)) { return ERTSSupplyRequestResult::RosterFull; }
		}
		else
		{
			if (C.bReinforcementUsed) { return ERTSSupplyRequestResult::ReinforcementUsed; }
			if (!HasRosterRoomForPurchase(C.AliveCount, PurchaseCount, C.RosterCap)) { return ERTSSupplyRequestResult::RosterFull; }
		}
		if (C.Balance < Cost) { return ERTSSupplyRequestResult::InsufficientFunds; }
		if (!bReinforcement)
		{
			if (C.bBusy) { return ERTSSupplyRequestResult::GroupBusy; }
			if (!C.bInAssemblyArea) { return ERTSSupplyRequestResult::NotInAssemblyArea; }
		}
		return ERTSSupplyRequestResult::Ok;
	}

	inline bool IsIncomeEligible(bool bEnabled, bool bOwnerFriendly, bool bContested, bool bEnemyPresent)
	{
		// Vacant B keeps ownership: friendly owner with no enemy present/contest still earns.
		return bEnabled && bOwnerFriendly && !bContested && !bEnemyPresent;
	}

	struct FIncomeState
	{
		int32 Balance = InitialBalance;
		double Accumulator = 0.0;
		int32 TotalEarned = 0;
	};

	// Shared real income rule: frozen (pause/briefing/buffer/terminal) keeps accumulator and pays nothing;
	// not eligible (contested/enemy present/lost) resets accumulator; eligible pays +2 per full game second up to cap.
	inline int32 AdvanceIncome(FIncomeState& S, float Dt, bool bFrozen, bool bIncomeEligible)
	{
		if (bFrozen)
		{
			return 0;
		}
		if (!bIncomeEligible)
		{
			S.Accumulator = 0.0;
			return 0;
		}
		if (!FMath::IsFinite(Dt) || Dt <= 0.0f)
		{
			return 0;
		}
		if (S.Balance >= MaxBalance)
		{
			S.Balance = MaxBalance;
			S.Accumulator = 0.0;
			return 0;
		}
		S.Accumulator += static_cast<double>(Dt);
		int32 Gained = 0;
		while (S.Accumulator + 1.0e-6 >= 1.0 && S.Balance < MaxBalance)
		{
			S.Accumulator = FMath::Max(0.0, S.Accumulator - 1.0);
			const int32 Before = S.Balance;
			S.Balance = FMath::Min(MaxBalance, S.Balance + IncomePerSecond);
			Gained += S.Balance - Before;
		}
		if (S.Balance >= MaxBalance)
		{
			S.Accumulator = 0.0;
		}
		S.TotalEarned += Gained;
		return Gained;
	}

	inline int32 NextSerialFromExisting(TConstArrayView<FName> ExistingKeys, const FString& Prefix)
	{
		int32 MaxSerial = 0;
		const FString PrefixWithUnderscore = Prefix + TEXT("_");
		for (const FName& Key : ExistingKeys)
		{
			const FString Text = Key.ToString();
			if (Text.StartsWith(PrefixWithUnderscore, ESearchCase::IgnoreCase))
			{
				const int32 Serial = FCString::Atoi(*Text.Mid(PrefixWithUnderscore.Len()));
				if (Serial > MaxSerial)
				{
					MaxSerial = Serial;
				}
			}
		}
		return MaxSerial + 1;
	}

	inline FName MakeUnitKey(const FString& Prefix, int32 Serial)
	{
		return FName(*FString::Printf(TEXT("%s_%02d"), *Prefix, Serial));
	}

	// Pure batch-key rule: every key about to be spawned must be free of existing and intra-batch duplicates.
	inline bool ValidateNewUnitBatchKeys(TConstArrayView<FName> ExistingKeys, FName GroupKey, const FString& UnitPrefix, int32 FirstSerial, int32 Count)
	{
		if (GroupKey.IsNone() || UnitPrefix.IsEmpty() || Count <= 0 || FirstSerial <= 0)
		{
			return false;
		}
		TSet<FName> Seen;
		Seen.Reserve(ExistingKeys.Num() + Count);
		for (const FName& Key : ExistingKeys)
		{
			if (!Key.IsNone()) { Seen.Add(Key); }
		}
		for (int32 Index = 0; Index < Count; ++Index)
		{
			const FName Key = MakeUnitKey(UnitPrefix, FirstSerial + Index);
			if (Key.IsNone() || Seen.Contains(Key))
			{
				return false;
			}
			Seen.Add(Key);
		}
		return true;
	}

	inline FString DescribeReject(ERTSSupplyRequestResult Result, int32 Cost, int32 Balance, int32 AliveCount, int32 RosterCap)
	{
		switch (Result)
		{
		case ERTSSupplyRequestResult::Disabled: return TEXT("补给系统未启用（仅战役模式 2 / Test_Combat）");
		case ERTSSupplyRequestResult::Paused: return TEXT("游戏已暂停 · 无法补员或增援");
		case ERTSSupplyRequestResult::Briefing: return TEXT("简报阶段 · 无法补员或增援");
		case ERTSSupplyRequestResult::Buffer: return TEXT("开局缓冲阶段 · 无法补员或增援");
		case ERTSSupplyRequestResult::Terminal: return TEXT("战斗已结束 · 无法补员或增援");
		case ERTSSupplyRequestResult::NotHoldingB: return TEXT("尚未控制 B 点前哨站 · 无法补员或增援");
		case ERTSSupplyRequestResult::Contested: return TEXT("B 点正被敌方争夺 · 无法补员或增援");
		case ERTSSupplyRequestResult::InsufficientFunds: return FString::Printf(TEXT("补给点不足（需要 %d，当前 %d）"), Cost, Balance);
		case ERTSSupplyRequestResult::InvalidGroup: return TEXT("该队伍不支持补员");
		case ERTSSupplyRequestResult::NotFriendlyGroup: return TEXT("仅蓝方队伍可补员");
		case ERTSSupplyRequestResult::NoMembers: return TEXT("队伍已无存活成员 · 无法补员");
		case ERTSSupplyRequestResult::RosterFull: return FString::Printf(TEXT("队伍已满编（%d/%d）· 无法补员"), AliveCount, RosterCap);
		case ERTSSupplyRequestResult::GroupBusy: return TEXT("队伍正在行军、排队、驻扎、等待或撤退 · 暂时无法补员");
		case ERTSSupplyRequestResult::NotInAssemblyArea: return TEXT("队伍不在 B 点西侧集合区（室外且距集合点 ≤1500cm）");
		case ERTSSupplyRequestResult::ReinforcementUsed: return TEXT("本局增援已使用（每局一次）");
		case ERTSSupplyRequestResult::SpawnBlocked: return TEXT("集合区附近没有可用的安全出生位置");
		default: return TEXT("可以执行");
		}
	}

	inline const TCHAR* ResultName(ERTSSupplyRequestResult Result)
	{
		switch (Result)
		{
		case ERTSSupplyRequestResult::Ok: return TEXT("Ok");
		case ERTSSupplyRequestResult::Disabled: return TEXT("Disabled");
		case ERTSSupplyRequestResult::Paused: return TEXT("Paused");
		case ERTSSupplyRequestResult::Briefing: return TEXT("Briefing");
		case ERTSSupplyRequestResult::Buffer: return TEXT("Buffer");
		case ERTSSupplyRequestResult::Terminal: return TEXT("Terminal");
		case ERTSSupplyRequestResult::NotHoldingB: return TEXT("NotHoldingB");
		case ERTSSupplyRequestResult::Contested: return TEXT("Contested");
		case ERTSSupplyRequestResult::InsufficientFunds: return TEXT("InsufficientFunds");
		case ERTSSupplyRequestResult::InvalidGroup: return TEXT("InvalidGroup");
		case ERTSSupplyRequestResult::NotFriendlyGroup: return TEXT("NotFriendlyGroup");
		case ERTSSupplyRequestResult::NoMembers: return TEXT("NoMembers");
		case ERTSSupplyRequestResult::RosterFull: return TEXT("RosterFull");
		case ERTSSupplyRequestResult::GroupBusy: return TEXT("GroupBusy");
		case ERTSSupplyRequestResult::NotInAssemblyArea: return TEXT("NotInAssemblyArea");
		case ERTSSupplyRequestResult::ReinforcementUsed: return TEXT("ReinforcementUsed");
		case ERTSSupplyRequestResult::SpawnBlocked: return TEXT("SpawnBlocked");
		default: return TEXT("Unknown");
		}
	}
}

void URTSCombatSimulation::ResetSupplyState()
{
	Supply = FSupplyState{};
	Supply.Balance = RTSSupply::InitialBalance;
	Supply.IncomeLogBaseBalance = Supply.Balance;
}

void URTSCombatSimulation::InitializeSupplyForScenario()
{
	ResetSupplyState();
	Supply.bEnabled = IsTestCombatMap() && bCampaignEnabled;
	UE_LOG(LogTemp, Display, TEXT("[RTSSupply] init enabled=%d balance=%d max=%d income=%d/s replaceCost=%d reinforceCost=%d reinforceGroup=%s"),
		Supply.bEnabled ? 1 : 0, Supply.Balance, RTSSupply::MaxBalance, RTSSupply::IncomePerSecond,
		RTSSupply::ReplacementCost, RTSSupply::ReinforcementCost, *RTSSupply::ReinforcementGroup().ToString());
}

bool URTSCombatSimulation::IsSupplyFrozen() const
{
	const UWorld* World = GetWorld();
	if (!World || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		return true;
	}
	if (World->IsPaused())
	{
		return true;
	}
	if (IsCampaignBriefingFrozen() || bBriefingActive)
	{
		return true;
	}
	if (bBufferActive)
	{
		return true;
	}
	return false;
}

bool URTSCombatSimulation::IsBControlledSafely() const
{
	return Garrison.bEnabled && Garrison.Owner == ERTSCaptureOwner::Friendly
		&& !Garrison.bContested && !Garrison.bEnemyPresent;
}

int32 URTSCombatSimulation::GetSupplyFriendlyAliveCount() const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Friendly)
		{
			++Count;
		}
	}
	return Count;
}

bool URTSCombatSimulation::ComputeGroupAliveCentroid(FName GroupKey, int32& OutAliveCount, FVector& OutCentroid) const
{
	OutAliveCount = 0;
	OutCentroid = FVector::ZeroVector;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.GroupKey != GroupKey || Unit.Faction != ERTSCombatFaction::Friendly)
		{
			continue;
		}
		OutCentroid += Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		++OutAliveCount;
	}
	if (OutAliveCount <= 0)
	{
		OutCentroid = FVector::ZeroVector;
		return false;
	}
	OutCentroid /= static_cast<double>(OutAliveCount);
	return true;
}

bool URTSCombatSimulation::IsGroupBusyForSupply(FName GroupKey) const
{
	UWorld* World = GetWorld();
	const URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	if (!Movement)
	{
		return true;
	}
	if (Movement->IsRetreating(GroupKey) || Movement->IsTerminalLocked())
	{
		return true;
	}
	if (const FSquadState* Squad = FindSquad(GroupKey))
	{
		if (Squad->bRetreating || Squad->RetreatPhase != ERTSCombatRetreatPhase::None || Squad->bRetreatDoorPending)
		{
			return true;
		}
	}
	if (GetGroupDoorWaitType(GroupKey) != ERTSDoorWaitType::None)
	{
		return true;
	}
	if (Garrison.bEnabled && (Garrison.ReservedGroup == GroupKey || HasAliveMemberInsideCampaignOutpost(GroupKey)))
	{
		return true;
	}
	FRTSSquadQueueSnapshot Queue;
	if (Movement->TryGetQueueSnapshot(GroupKey, Queue) && Queue.bValid)
	{
		if (Queue.bHasActive || Queue.Pending.Num() > 0 || Queue.bTemporaryPause || Queue.bHolding)
		{
			return true;
		}
		return false;
	}
	// Live members exist but movement has not registered this group yet: treat as busy/unverifiable.
	int32 Alive = 0;
	FVector Centroid = FVector::ZeroVector;
	if (ComputeGroupAliveCentroid(GroupKey, Alive, Centroid) && Alive > 0)
	{
		return true;
	}
	return false;
}

bool URTSCombatSimulation::IsGroupInSupplyAssemblyArea(FName GroupKey, int32& OutAliveCount, FVector& OutCentroid, float& OutExitDistance) const
{
	OutAliveCount = 0;
	OutCentroid = FVector::ZeroVector;
	OutExitDistance = -1.0f;
	if (!ComputeGroupAliveCentroid(GroupKey, OutAliveCount, OutCentroid) || OutAliveCount <= 0)
	{
		return false;
	}
	OutExitDistance = static_cast<float>(FVector::Dist2D(OutCentroid, Garrison.ExitLocation));
	const bool bOutdoors = !IsPointInsideCampaignOutpost(OutCentroid) && !HasAliveMemberInsideCampaignOutpost(GroupKey);
	return bOutdoors && OutExitDistance <= RTSSupply::AssemblyRadiusCm;
}

bool URTSCombatSimulation::ValidateSupplySpawnBatch(int32 Count, TArray<FVector>& OutLocations, const FVector& ExitLocation) const
{
	OutLocations.Reset();
	if (Count <= 0)
	{
		return false;
	}
	UWorld* World = GetWorld();
	if (!World)
	{
		return false;
	}
	TArray<FVector> ExistingPositions;
	ExistingPositions.Reserve(Units.Num());
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		ExistingPositions.Add(Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation);
	}

	TArray<FVector2D> Candidates;
	const double XOffsets[] = { -240.0, -480.0, -720.0, -960.0 };
	const double YOffsets[] = { 0.0, 300.0, -300.0, 600.0, -600.0, 900.0, -900.0 };
	for (const double XOffset : XOffsets)
	{
		for (const double YOffset : YOffsets)
		{
			const FVector2D Base(ExitLocation.X + XOffset, ExitLocation.Y + YOffset);
			if (Base.X > ExitLocation.X - RTSSupply::SpawnWestClearanceCm)
			{
				continue;
			}
			if (FVector::Dist2D(FVector(Base.X, Base.Y, ExitLocation.Z), ExitLocation) > RTSSupply::SpawnMaxDistanceFromExitCm)
			{
				continue;
			}
			Candidates.Add(Base);
		}
	}
	Candidates.Sort([&ExitLocation](const FVector2D& A, const FVector2D& B)
	{
		const double DA = FVector::DistSquared2D(FVector(A.X, A.Y, ExitLocation.Z), ExitLocation);
		const double DB = FVector::DistSquared2D(FVector(B.X, B.Y, ExitLocation.Z), ExitLocation);
		if (DA != DB)
		{
			return DA < DB;
		}
		if (A.Y != B.Y)
		{
			return A.Y < B.Y;
		}
		return A.X < B.X;
	});

	const FCollisionQueryParams GroundQuery(SCENE_QUERY_STAT(RTSSupplyGround), true);
	const FCollisionQueryParams OverlapQuery(SCENE_QUERY_STAT(RTSSupplySpawnClearance), true);
	const FCollisionObjectQueryParams WorldStaticQuery(ECC_WorldStatic);
	const FVector DoorLocation = RTSGarrison::MakeDoorLocation();
	for (const FVector2D& Base : Candidates)
	{
		if (OutLocations.Num() >= Count)
		{
			break;
		}
		const FVector TraceXY(Base.X, Base.Y, ExitLocation.Z);
		FHitResult Ground;
		if (!World->LineTraceSingleByObjectType(Ground, TraceXY + FVector(0.0, 0.0, 4000.0), TraceXY - FVector(0.0, 0.0, 4000.0),
			WorldStaticQuery, GroundQuery))
		{
			continue;
		}
		if (Ground.ImpactPoint.Z > RTSSupply::SpawnGroundMaxZ || Ground.ImpactPoint.Z < RTSSupply::SpawnGroundMinZ)
		{
			continue;
		}
		const FVector Candidate = Ground.ImpactPoint + FVector(0.0, 0.0, 4.0);
		if (IsPointInsideCampaignOutpost(Candidate))
		{
			continue;
		}
		// Keep clear of the outpost walls / interior and the west door threshold zone.
		if (Garrison.bEnabled
			&& FMath::Abs(Candidate.X - Garrison.Center.X) <= Garrison.HalfWidth + RTSSupply::OutpostAvoidMarginCm
			&& FMath::Abs(Candidate.Y - Garrison.Center.Y) <= Garrison.HalfHeight + RTSSupply::OutpostAvoidMarginCm)
		{
			continue;
		}
		if (FMath::Abs(Candidate.X - DoorLocation.X) <= RTSGarrison::DoorSafeHalfDepth
			&& FMath::Abs(Candidate.Y - DoorLocation.Y) <= RTSGarrison::DoorSafeHalfWidth)
		{
			continue;
		}
		// Avoid relic capture zone A and evacuation zone E.
		if (CaptureConfig.Radius > 0.0f
			&& FVector::Dist2D(Candidate, CaptureConfig.Center) <= CaptureConfig.Radius + RTSSupply::SpawnZoneMarginCm)
		{
			continue;
		}
		if (CampaignConfig.EvacRadius > 0.0f
			&& FVector::Dist2D(Candidate, CampaignConfig.EvacCenter) <= CampaignConfig.EvacRadius + RTSSupply::SpawnZoneMarginCm)
		{
			continue;
		}
		if (World->OverlapAnyTestByObjectType(Candidate + FVector(0.0, 0.0, RTSSupply::SpawnCapsuleProbeHeight), FQuat::Identity,
			WorldStaticQuery, FCollisionShape::MakeSphere(static_cast<float>(RTSSupply::SpawnCapsuleSphereRadius)), OverlapQuery))
		{
			continue;
		}
		bool bSpacingOk = true;
		for (const FVector& Existing : ExistingPositions)
		{
			if (FVector::DistSquared2D(Existing, Candidate) < FMath::Square(RTSSupply::SpawnSpacingCm))
			{
				bSpacingOk = false;
				break;
			}
		}
		if (bSpacingOk)
		{
			for (const FVector& Chosen : OutLocations)
			{
				if (FVector::DistSquared2D(Chosen, Candidate) < FMath::Square(RTSSupply::SpawnSpacingCm))
				{
					bSpacingOk = false;
					break;
				}
			}
		}
		if (!bSpacingOk)
		{
			continue;
		}
		OutLocations.Add(Candidate);
	}
	return OutLocations.Num() == Count;
}

void URTSCombatSimulation::LogSupplyEvent(const TCHAR* Kind, const TCHAR* Result, FName GroupKey, int32 Before, int32 After, int32 AliveCount, const FString& Detail) const
{
	UE_LOG(LogTemp, Display, TEXT("[RTSSupply] kind=%s result=%s group=%s alive=%d before=%d after=%d detail=%s"),
		Kind, Result, GroupKey.IsNone() ? TEXT("-") : *GroupKey.ToString(), AliveCount, Before, After, *Detail);
}

void URTSCombatSimulation::UpdateSupplyState(double DeltaSeconds)
{
	if (!Supply.bEnabled)
	{
		return;
	}
	if (IsSupplyFrozen())
	{
		Supply.bWasIncomeEligible = false;
		Supply.IncomeLogTimer = 0.0f;
		return;
	}
	const bool bEligible = IsBControlledSafely();
	RTSSupply::FIncomeState State;
	State.Balance = Supply.Balance;
	State.Accumulator = Supply.IncomeAccumulator;
	State.TotalEarned = Supply.TotalIncomeEarned;
	const float Dt = FMath::IsFinite(DeltaSeconds) ? static_cast<float>(FMath::Max(0.0, DeltaSeconds)) : 0.0f;
	const int32 Gained = RTSSupply::AdvanceIncome(State, Dt, false, bEligible);
	Supply.Balance = State.Balance;
	Supply.IncomeAccumulator = State.Accumulator;
	Supply.TotalIncomeEarned = State.TotalEarned;
	if (Gained > 0)
	{
		Supply.IncomeLogTimer += Dt;
		const bool bCapReached = Supply.Balance >= RTSSupply::MaxBalance;
		const bool bFirstGain = !Supply.bWasIncomeEligible;
		const bool bInterval = Supply.IncomeLogTimer >= RTSSupply::IncomeLogIntervalSeconds;
		const bool bCapLog = bCapReached && !Supply.bCapIncomeLogged;
		if (bFirstGain || bInterval || bCapLog)
		{
			const int32 LogBefore = Supply.IncomeLogBaseBalance;
			LogSupplyEvent(TEXT("Income"), TEXT("ok"), FName(TEXT("Blue")), LogBefore, Supply.Balance, GetSupplyFriendlyAliveCount(),
				FString::Printf(TEXT("gained=%d acc=%.2f cap=%d"), Supply.Balance - LogBefore, Supply.IncomeAccumulator, bCapReached ? 1 : 0));
			Supply.IncomeLogBaseBalance = Supply.Balance;
			Supply.IncomeLogTimer = 0.0f;
		}
		Supply.bCapIncomeLogged = bCapReached;
	}
	else if (bEligible && Supply.Balance < RTSSupply::MaxBalance)
	{
		Supply.IncomeLogTimer += Dt;
	}
	if (!bEligible && Supply.bWasIncomeEligible)
	{
		const TCHAR* Reason = Garrison.bContested ? TEXT("contested") : (Garrison.bEnemyPresent ? TEXT("enemy_present") : TEXT("b_lost"));
		LogSupplyEvent(TEXT("Income"), TEXT("stop"), FName(TEXT("Blue")), Supply.Balance, Supply.Balance, GetSupplyFriendlyAliveCount(),
			FString::Printf(TEXT("reason=%s"), Reason));
		Supply.IncomeLogBaseBalance = Supply.Balance;
		Supply.IncomeLogTimer = 0.0f;
		Supply.bCapIncomeLogged = false;
	}
	if (Supply.Balance < RTSSupply::MaxBalance)
	{
		Supply.bCapIncomeLogged = false;
	}
	Supply.bWasIncomeEligible = bEligible;
}

bool URTSCombatSimulation::SpawnSupplyMembers(FName GroupKey, int32 Count, int32 Cost, const TCHAR* Kind, FString& OutNotice)
{
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	RTSSupply::FGroupRule Rule;
	if (!World || !Movement || !RTSSupply::FindGroupRule(GroupKey, Rule))
	{
		OutNotice = TEXT("增援生成环境不可用 · 未扣除补给点");
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, 0, TEXT("reason=no_world_or_movement"));
		return false;
	}
	int32 GroupAlive = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == GroupKey)
		{
			++GroupAlive;
		}
	}
	if (!RTSSupply::HasRosterRoomForPurchase(GroupAlive, Count, Rule.RosterCap))
	{
		OutNotice = RTSSupply::DescribeReject(ERTSSupplyRequestResult::RosterFull, Cost, Supply.Balance, GroupAlive, Rule.RosterCap);
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, GroupAlive, TEXT("reason=RosterFull"));
		return false;
	}
	TArray<FVector> Locations;
	if (!ValidateSupplySpawnBatch(Count, Locations, Garrison.ExitLocation))
	{
		OutNotice = RTSSupply::DescribeReject(ERTSSupplyRequestResult::SpawnBlocked, Cost, Supply.Balance, GroupAlive, Rule.RosterCap);
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, GroupAlive, TEXT("reason=SpawnBlocked"));
		return false;
	}
	TArray<FName> ExistingKeys;
	ExistingKeys.Reserve(Units.Num() + 8);
	for (const FUnit& Unit : Units)
	{
		ExistingKeys.Add(Unit.UnitKey);
	}
	for (const FRTSSquadMemberState& Member : Movement->GetMembers(GroupKey))
	{
		if (!Member.Key.IsNone()) { ExistingKeys.Add(Member.Key); }
	}
	const int32 FirstSerial = RTSSupply::NextSerialFromExisting(ExistingKeys, FString(Rule.UnitPrefix));
	if (!RTSSupply::ValidateNewUnitBatchKeys(ExistingKeys, GroupKey, FString(Rule.UnitPrefix), FirstSerial, Count))
	{
		OutNotice = TEXT("新兵编号冲突 · 未扣除补给点");
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, GroupAlive, TEXT("reason=batch_key_conflict"));
		return false;
	}
	const bool bSquadExistedBefore = Squads.Contains(GroupKey);
	const bool bMovementGroupExistedBefore = Movement->HasGroup(GroupKey);
	const FLinearColor FriendlyColor(0.04f, 0.43f, 1.0f);
	TArray<ARTSSelectionMember*> Spawned;
	TArray<FName> NewKeys;
	Spawned.Reserve(Count);
	NewKeys.Reserve(Count);
	auto RollbackBatch = [&]()
	{
		for (ARTSSelectionMember* Actor : Spawned)
		{
			if (IsValid(Actor))
			{
				Movement->UnregisterMember(*Actor);
			}
		}
		if (!bMovementGroupExistedBefore)
		{
			// Only remove a movement group this batch created and that is still empty/pristine; UnregisterMember keeps its global semantics.
			Movement->RemoveEmptyGroupIfPristine(GroupKey);
		}
		if (NewKeys.Num() > 0)
		{
			TSet<FName> NewKeySet;
			NewKeySet.Reserve(NewKeys.Num());
			for (const FName& Key : NewKeys) { NewKeySet.Add(Key); }
			Units.RemoveAll([&NewKeySet](const FUnit& Unit)
			{
				return NewKeySet.Contains(Unit.UnitKey);
			});
		}
		if (!bSquadExistedBefore)
		{
			const bool bSquadStillEmpty = !Units.ContainsByPredicate([&GroupKey](const FUnit& Unit) { return Unit.GroupKey == GroupKey; });
			if (bSquadStillEmpty)
			{
				Squads.Remove(GroupKey);
			}
		}
		for (ARTSSelectionMember* Actor : Spawned)
		{
			if (IsValid(Actor))
			{
				Actor->Destroy();
			}
		}
	};
	bool bAllInitialized = true;
	for (int32 Index = 0; Index < Count; ++Index)
	{
		const FName MemberKey = RTSSupply::MakeUnitKey(FString(Rule.UnitPrefix), FirstSerial + Index);
		FRotator Facing = (Garrison.ExitLocation - Locations[Index]).Rotation();
		Facing.Pitch = 0.0f;
		Facing.Roll = 0.0f;
		const FTransform Pose(Facing, Locations[Index]);
		ARTSSelectionMember* Actor = World->SpawnActorDeferred<ARTSSelectionMember>(ARTSSelectionMember::StaticClass(), Pose,
			nullptr, nullptr, ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
		if (Actor && Actor->InitializeCombatMember(MemberKey, GroupKey, FriendlyColor, ERTSCombatFaction::Friendly))
		{
			Actor->FinishSpawning(Pose);
			Spawned.Add(Actor);
			NewKeys.Add(MemberKey);
		}
		else
		{
			if (Actor)
			{
				Actor->Destroy();
			}
			bAllInitialized = false;
			break;
		}
	}
	if (!bAllInitialized || Spawned.Num() != Count)
	{
		RollbackBatch();
		OutNotice = TEXT("新兵生成失败 · 已回滚且未扣除补给点");
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, GroupAlive, TEXT("reason=spawn_init_failed_rollback"));
		return false;
	}
	for (ARTSSelectionMember* Actor : Spawned)
	{
		RegisterCombatUnit(*Actor, Actor->GetSelectionMemberKey(), GroupKey, ERTSCombatFaction::Friendly);
	}
	bool bCombatOk = true;
	for (ARTSSelectionMember* Actor : Spawned)
	{
		const int32 UnitIndex = FindUnitIndexByKey(Actor->GetSelectionMemberKey());
		if (!Units.IsValidIndex(UnitIndex)
			|| Units[UnitIndex].Actor.Get() != Actor
			|| Units[UnitIndex].GroupKey != GroupKey
			|| Units[UnitIndex].Faction != ERTSCombatFaction::Friendly)
		{
			bCombatOk = false;
			break;
		}
	}
	if (!bCombatOk)
	{
		RollbackBatch();
		OutNotice = TEXT("新兵战斗注册失败 · 已回滚且未扣除补给点");
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, GroupAlive, TEXT("reason=combat_register_failed_rollback"));
		return false;
	}
	bool bMovementOk = true;
	for (ARTSSelectionMember* Actor : Spawned)
	{
		if (!Movement->RegisterMember(*Actor))
		{
			bMovementOk = false;
		}
	}
	if (bMovementOk)
	{
		TSet<FName> RegisteredKeys;
		for (const FRTSSquadMemberState& Member : Movement->GetMembers(GroupKey))
		{
			if (Member.Actor.IsValid())
			{
				RegisteredKeys.Add(Member.Key);
			}
		}
		for (ARTSSelectionMember* Actor : Spawned)
		{
			if (!RegisteredKeys.Contains(Actor->GetSelectionMemberKey()))
			{
				bMovementOk = false;
				break;
			}
		}
	}
	if (!bMovementOk)
	{
		RollbackBatch();
		OutNotice = TEXT("新兵编队注册失败 · 已回滚且未扣除补给点");
		LogSupplyEvent(Kind, TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, GroupAlive, TEXT("reason=movement_register_failed_rollback"));
		return false;
	}
	// Publish new friendly observers immediately on the fog grid's current clock (read-only contact refresh).
	SyncFogContacts();
	const int32 Before = Supply.Balance;
	Supply.Balance = FMath::Max(0, Supply.Balance - Cost);
	Supply.IncomeLogBaseBalance = Supply.Balance;
	Supply.bWasIncomeEligible = false;
	if (FCString::Stricmp(Kind, TEXT("Reinforce")) == 0)
	{
		Supply.bReinforcementUsed = true;
		Supply.TotalReinforcements += Count;
	}
	else
	{
		Supply.ReplacementCounts.FindOrAdd(GroupKey) += Count;
		Supply.TotalReplacements += Count;
	}
	int32 GroupAliveAfter = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == GroupKey)
		{
			++GroupAliveAfter;
		}
	}
	FString KeyList;
	for (const FName& Key : NewKeys)
	{
		if (!KeyList.IsEmpty()) { KeyList += TEXT(","); }
		KeyList += Key.ToString();
	}
	if (FCString::Stricmp(Kind, TEXT("Reinforce")) == 0)
	{
		OutNotice = FString::Printf(TEXT("已在西侧集结区部署增援 %s（%d 人，-%d，余额 %d）"), *GroupKey.ToString(), Count, Cost, Supply.Balance);
	}
	else
	{
		OutNotice = FString::Printf(TEXT("已为 %s 补充 %d 名队员（-%d，余额 %d）"), *GroupKey.ToString(), Count, Cost, Supply.Balance);
	}
	LogSupplyEvent(Kind, TEXT("success"), GroupKey, Before, Supply.Balance, GroupAliveAfter,
		FString::Printf(TEXT("spawned=%d members=%s movement=%d"), Count, *KeyList, bMovementOk ? 1 : 0));
	return true;
}

bool URTSCombatSimulation::RequestReplacement(FName GroupKey, FString& OutNotice)
{
	OutNotice.Reset();
	UWorld* World = GetWorld();
	RTSSupply::FGroupRule Rule;
	const bool bKnownGroup = RTSSupply::FindGroupRule(GroupKey, Rule);
	RTSSupply::FRequestContext Ctx;
	Ctx.bEnabled = Supply.bEnabled && IsTestCombatMap() && bCampaignEnabled;
	Ctx.bPaused = World ? World->IsPaused() : true;
	Ctx.bBriefing = IsCampaignBriefingFrozen() || bBriefingActive;
	Ctx.bBuffer = bBufferActive;
	Ctx.bTerminal = !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing;
	Ctx.bFriendlyHoldsB = Garrison.bEnabled && Garrison.Owner == ERTSCaptureOwner::Friendly;
	Ctx.bContested = Garrison.bContested;
	Ctx.bEnemyPresent = Garrison.bEnemyPresent;
	Ctx.Balance = Supply.Balance;
	Ctx.bGroupValid = bKnownGroup;
	const FSquadState* Squad = FindSquad(GroupKey);
	bool bPresent = Squad != nullptr;
	int32 Alive = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.GroupKey != GroupKey) { continue; }
		bPresent = true;
		if (Unit.bAlive) { ++Alive; }
	}
	Ctx.bGroupFriendly = Squad ? Squad->Faction == ERTSCombatFaction::Friendly : bKnownGroup;
	Ctx.bReplacementAllowed = bKnownGroup && Rule.bReplacementAllowed;
	Ctx.bGroupPresent = bPresent;
	Ctx.AliveCount = Alive;
	Ctx.RosterCap = bKnownGroup ? Rule.RosterCap : 0;
	Ctx.bBusy = bKnownGroup ? IsGroupBusyForSupply(GroupKey) : false;
	int32 AreaAlive = 0;
	FVector Centroid = FVector::ZeroVector;
	float ExitDistance = -1.0f;
	Ctx.bInAssemblyArea = bKnownGroup ? IsGroupInSupplyAssemblyArea(GroupKey, AreaAlive, Centroid, ExitDistance) : false;
	const int32 Cost = bKnownGroup ? Rule.ReplacementCost : RTSSupply::ReplacementCost;
	const ERTSSupplyRequestResult Result = RTSSupply::EvaluateRequest(Ctx, false);
	if (Result != ERTSSupplyRequestResult::Ok)
	{
		OutNotice = RTSSupply::DescribeReject(Result, Cost, Supply.Balance, Alive, Ctx.RosterCap);
		LogSupplyEvent(TEXT("Replace"), TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, Alive,
			FString::Printf(TEXT("reason=%s"), RTSSupply::ResultName(Result)));
		return false;
	}
	return SpawnSupplyMembers(GroupKey, RTSSupply::ReplacementUnits, Cost, TEXT("Replace"), OutNotice);
}

bool URTSCombatSimulation::RequestReinforcement(FString& OutNotice)
{
	OutNotice.Reset();
	UWorld* World = GetWorld();
	const FName GroupKey = RTSSupply::ReinforcementGroup();
	RTSSupply::FRequestContext Ctx;
	Ctx.bEnabled = Supply.bEnabled && IsTestCombatMap() && bCampaignEnabled;
	Ctx.bPaused = World ? World->IsPaused() : true;
	Ctx.bBriefing = IsCampaignBriefingFrozen() || bBriefingActive;
	Ctx.bBuffer = bBufferActive;
	Ctx.bTerminal = !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing;
	Ctx.bFriendlyHoldsB = Garrison.bEnabled && Garrison.Owner == ERTSCaptureOwner::Friendly;
	Ctx.bContested = Garrison.bContested;
	Ctx.bEnemyPresent = Garrison.bEnemyPresent;
	Ctx.Balance = Supply.Balance;
	Ctx.bGroupValid = true;
	Ctx.bGroupFriendly = true;
	Ctx.bReplacementAllowed = true;
	Ctx.bGroupPresent = true;
	int32 Alive = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == GroupKey) { ++Alive; }
	}
	Ctx.AliveCount = Alive;
	Ctx.RosterCap = RTSSupply::ReinforcementRosterCap;
	Ctx.bBusy = false;
	Ctx.bInAssemblyArea = true;
	Ctx.bReinforcementUsed = Supply.bReinforcementUsed;
	const ERTSSupplyRequestResult Result = RTSSupply::EvaluateRequest(Ctx, true);
	if (Result != ERTSSupplyRequestResult::Ok)
	{
		OutNotice = RTSSupply::DescribeReject(Result, RTSSupply::ReinforcementCost, Supply.Balance, Alive, Ctx.RosterCap);
		LogSupplyEvent(TEXT("Reinforce"), TEXT("reject"), GroupKey, Supply.Balance, Supply.Balance, Alive,
			FString::Printf(TEXT("reason=%s"), RTSSupply::ResultName(Result)));
		return false;
	}
	return SpawnSupplyMembers(GroupKey, RTSSupply::ReinforcementUnits, RTSSupply::ReinforcementCost, TEXT("Reinforce"), OutNotice);
}

FRTSSupplySnapshot URTSCombatSimulation::GetSupplySnapshot() const
{
	FRTSSupplySnapshot Snapshot;
	Snapshot.bEnabled = Supply.bEnabled;
	Snapshot.bFrozen = IsSupplyFrozen();
	Snapshot.bFriendlyHoldsB = Garrison.bEnabled && Garrison.Owner == ERTSCaptureOwner::Friendly;
	Snapshot.bContested = Garrison.bContested || Garrison.bEnemyPresent;
	Snapshot.BOwner = Garrison.Owner;
	Snapshot.Balance = Supply.Balance;
	Snapshot.InitialBalance = RTSSupply::InitialBalance;
	Snapshot.MaxBalance = RTSSupply::MaxBalance;
	Snapshot.IncomePerSecond = RTSSupply::IncomePerSecond;
	Snapshot.IncomeAccumulator = static_cast<float>(Supply.IncomeAccumulator);
	Snapshot.ReplacementCost = RTSSupply::ReplacementCost;
	Snapshot.ReinforcementCost = RTSSupply::ReinforcementCost;
	Snapshot.ReplacementUnits = RTSSupply::ReplacementUnits;
	Snapshot.ReinforcementUnits = RTSSupply::ReinforcementUnits;
	Snapshot.bReinforcementUsed = Supply.bReinforcementUsed;
	Snapshot.AssemblyRadius = RTSSupply::AssemblyRadiusCm;
	Snapshot.ExitLocation = Garrison.ExitLocation;
	Snapshot.ReinforcementGroupKey = RTSSupply::ReinforcementGroup();
	Snapshot.TotalIncomeEarned = Supply.TotalIncomeEarned;
	Snapshot.TotalReplacements = Supply.TotalReplacements;
	Snapshot.TotalReinforcements = Supply.TotalReinforcements;
	Snapshot.bIncomeEligible = RTSSupply::IsIncomeEligible(Snapshot.bEnabled, Snapshot.bFriendlyHoldsB, Garrison.bContested, Garrison.bEnemyPresent);
	Snapshot.bIncomeActive = Snapshot.bIncomeEligible && !Snapshot.bFrozen && Snapshot.Balance < Snapshot.MaxBalance;

	const FName GroupKeys[3] = { FName(TEXT("P02_Combat_G1")), FName(TEXT("P02_Combat_G3")), RTSSupply::ReinforcementGroup() };
	for (const FName Key : GroupKeys)
	{
		FRTSSupplyGroupSnapshot Group;
		Group.GroupKey = Key;
		RTSSupply::FGroupRule Rule;
		RTSSupply::FindGroupRule(Key, Rule);
		Group.RosterCap = Rule.RosterCap;
		Group.ReplacementsMade = Supply.ReplacementCounts.FindRef(Key);
		const FSquadState* Squad = FindSquad(Key);
		bool bPresent = Squad != nullptr;
		int32 Alive = 0;
		for (const FUnit& Unit : Units)
		{
			if (Unit.GroupKey != Key) { continue; }
			bPresent = true;
			if (Unit.bAlive) { ++Alive; }
		}
		Group.bPresent = bPresent;
		Group.AliveCount = Alive;
		int32 AreaAlive = 0;
		FVector Centroid = FVector::ZeroVector;
		float ExitDistance = -1.0f;
		Group.bInAssemblyArea = IsGroupInSupplyAssemblyArea(Key, AreaAlive, Centroid, ExitDistance);
		Group.Centroid = Centroid;
		Group.ExitDistance = ExitDistance;
		RTSSupply::FRequestContext Ctx;
		Ctx.bEnabled = Snapshot.bEnabled && IsTestCombatMap() && bCampaignEnabled;
		const UWorld* World = GetWorld();
		Ctx.bPaused = World ? World->IsPaused() : true;
		Ctx.bBriefing = IsCampaignBriefingFrozen() || bBriefingActive;
		Ctx.bBuffer = bBufferActive;
		Ctx.bTerminal = !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing;
		Ctx.bFriendlyHoldsB = Garrison.bEnabled && Garrison.Owner == ERTSCaptureOwner::Friendly;
		Ctx.bContested = Garrison.bContested;
		Ctx.bEnemyPresent = Garrison.bEnemyPresent;
		Ctx.Balance = Supply.Balance;
		Ctx.bGroupValid = true;
		Ctx.bGroupFriendly = Squad ? Squad->Faction == ERTSCombatFaction::Friendly : true;
		Ctx.bReplacementAllowed = Rule.bReplacementAllowed;
		Ctx.bGroupPresent = bPresent;
		Ctx.AliveCount = Alive;
		Ctx.RosterCap = Rule.RosterCap;
		Ctx.bBusy = IsGroupBusyForSupply(Key);
		Ctx.bInAssemblyArea = Group.bInAssemblyArea;
		Group.bReplacementEligible = RTSSupply::EvaluateRequest(Ctx, false) == ERTSSupplyRequestResult::Ok;
		Snapshot.Groups.Add(Group);
	}
	Snapshot.FriendlyAlive = GetSupplyFriendlyAliveCount();
	return Snapshot;
}

ERTSSupplyProductionStopReason URTSCombatSimulation::GetSupplyProductionStopReason(const FRTSSupplySnapshot& Snapshot) const
{
	if (!Snapshot.bEnabled) { return ERTSSupplyProductionStopReason::Disabled; }
	if (Snapshot.bFrozen) { return ERTSSupplyProductionStopReason::Frozen; }
	if (!Snapshot.bFriendlyHoldsB) { return ERTSSupplyProductionStopReason::NotHoldingB; }
	if (Snapshot.bContested) { return ERTSSupplyProductionStopReason::Contested; }
	if (Snapshot.Balance >= Snapshot.MaxBalance) { return ERTSSupplyProductionStopReason::AtCap; }
	return ERTSSupplyProductionStopReason::None;
}

ERTSSupplyRequestResult URTSCombatSimulation::EvaluateSupplyRequestFromSnapshot(const FRTSSupplySnapshot& Snapshot, FName GroupKey, bool bReinforcement, FRTSSupplyRequestStatus* OutStatus) const
{
	FRTSSupplyRequestStatus Status;
	Status.Balance = Snapshot.Balance;
	Status.bIncomeActive = Snapshot.bIncomeActive;
	Status.ProductionStopReason = GetSupplyProductionStopReason(Snapshot);

	const FName TargetGroup = bReinforcement
		? (Snapshot.ReinforcementGroupKey.IsNone() ? RTSSupply::ReinforcementGroup() : Snapshot.ReinforcementGroupKey)
		: GroupKey;
	const FRTSSupplyGroupSnapshot* GroupSnap = nullptr;
	for (const FRTSSupplyGroupSnapshot& Group : Snapshot.Groups)
	{
		if (Group.GroupKey == TargetGroup)
		{
			GroupSnap = &Group;
			break;
		}
	}
	RTSSupply::FGroupRule Rule;
	const bool bKnownGroup = RTSSupply::FindGroupRule(TargetGroup, Rule);
	Status.Cost = bReinforcement ? RTSSupply::ReinforcementCost : (bKnownGroup ? Rule.ReplacementCost : RTSSupply::ReplacementCost);
	Status.AliveCount = GroupSnap ? GroupSnap->AliveCount : 0;
	Status.RosterCap = GroupSnap ? GroupSnap->RosterCap : (bKnownGroup ? Rule.RosterCap : 0);
	Status.bInAssemblyArea = GroupSnap ? GroupSnap->bInAssemblyArea : false;

	UWorld* World = GetWorld();
	const URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	const FSquadState* Squad = FindSquad(TargetGroup);
	Status.bRetreating = (Movement && Movement->IsRetreating(TargetGroup))
		|| (Squad && (Squad->bRetreating || Squad->RetreatPhase != ERTSCombatRetreatPhase::None || Squad->bRetreatDoorPending));
	Status.bWaitingDoor = GetGroupDoorWaitType(TargetGroup) != ERTSDoorWaitType::None;
	Status.bGarrisoned = Garrison.bEnabled && (Garrison.ReservedGroup == TargetGroup || HasAliveMemberInsideCampaignOutpost(TargetGroup));
	if (!Movement)
	{
		Status.bBusy = true;
		Status.BusyReason = ERTSSupplyGroupBusyReason::Unregistered;
	}
	else if (Movement->IsTerminalLocked())
	{
		Status.bBusy = true;
		Status.BusyReason = ERTSSupplyGroupBusyReason::TerminalLocked;
	}
	else if (Movement->IsRetreating(TargetGroup)
		|| (Squad && (Squad->bRetreating || Squad->RetreatPhase != ERTSCombatRetreatPhase::None || Squad->bRetreatDoorPending)))
	{
		Status.bBusy = true;
		Status.BusyReason = ERTSSupplyGroupBusyReason::Retreating;
	}
	else if (Status.bWaitingDoor)
	{
		Status.bBusy = true;
		Status.BusyReason = ERTSSupplyGroupBusyReason::WaitingDoor;
	}
	else if (Status.bGarrisoned)
	{
		Status.bBusy = true;
		Status.BusyReason = ERTSSupplyGroupBusyReason::Garrisoned;
	}
	else
	{
		FRTSSquadQueueSnapshot Queue;
		if (Movement->TryGetQueueSnapshot(TargetGroup, Queue) && Queue.bValid)
		{
			if (Queue.bHolding)
			{
				Status.bBusy = true;
				Status.BusyReason = ERTSSupplyGroupBusyReason::Holding;
			}
			else if (Queue.bTemporaryPause)
			{
				Status.bBusy = true;
				Status.BusyReason = ERTSSupplyGroupBusyReason::TemporaryPause;
			}
			else if (Queue.Pending.Num() > 0)
			{
				Status.bBusy = true;
				Status.BusyReason = ERTSSupplyGroupBusyReason::QueuePending;
			}
			else if (Queue.bHasActive)
			{
				Status.bBusy = true;
				Status.BusyReason = ERTSSupplyGroupBusyReason::Moving;
			}
		}
		else
		{
			int32 Alive = 0;
			FVector Centroid = FVector::ZeroVector;
			if (ComputeGroupAliveCentroid(TargetGroup, Alive, Centroid) && Alive > 0)
			{
				Status.bBusy = true;
				Status.BusyReason = ERTSSupplyGroupBusyReason::Unregistered;
			}
		}
	}

	RTSSupply::FRequestContext Ctx;
	Ctx.bEnabled = Snapshot.bEnabled;
	Ctx.bPaused = World ? World->IsPaused() : true;
	Ctx.bBriefing = IsCampaignBriefingFrozen() || bBriefingActive;
	Ctx.bBuffer = bBufferActive;
	Ctx.bTerminal = !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing;
	Ctx.bFriendlyHoldsB = Snapshot.bFriendlyHoldsB;
	Ctx.bContested = Snapshot.bContested;
	Ctx.bEnemyPresent = false;
	Ctx.Balance = Snapshot.Balance;
	if (!bReinforcement)
	{
		int32 Alive = GroupSnap ? GroupSnap->AliveCount : 0;
		bool bPresent = GroupSnap ? GroupSnap->bPresent : (Squad != nullptr);
		bool bInAssembly = GroupSnap ? GroupSnap->bInAssemblyArea : false;
		if (!GroupSnap && bKnownGroup)
		{
			for (const FUnit& Unit : Units)
			{
				if (Unit.GroupKey != TargetGroup) { continue; }
				bPresent = true;
				if (Unit.bAlive) { ++Alive; }
			}
			int32 AreaAlive = 0;
			FVector Centroid = FVector::ZeroVector;
			float ExitDistance = -1.0f;
			bInAssembly = IsGroupInSupplyAssemblyArea(TargetGroup, AreaAlive, Centroid, ExitDistance);
		}
		Ctx.bGroupValid = bKnownGroup;
		Ctx.bGroupFriendly = Squad ? Squad->Faction == ERTSCombatFaction::Friendly : bKnownGroup;
		Ctx.bReplacementAllowed = bKnownGroup && Rule.bReplacementAllowed;
		Ctx.bGroupPresent = bPresent;
		Ctx.AliveCount = Alive;
		Ctx.RosterCap = bKnownGroup ? Rule.RosterCap : 0;
		Ctx.bBusy = Status.bBusy;
		Ctx.bInAssemblyArea = bKnownGroup ? bInAssembly : false;
		Status.AliveCount = Alive;
		Status.RosterCap = Ctx.RosterCap;
		Status.bInAssemblyArea = bInAssembly;
	}
	else
	{
		int32 Alive = GroupSnap ? GroupSnap->AliveCount : 0;
		if (!GroupSnap)
		{
			for (const FUnit& Unit : Units)
			{
				if (Unit.bAlive && Unit.GroupKey == TargetGroup) { ++Alive; }
			}
		}
		Ctx.bGroupValid = true;
		Ctx.bGroupFriendly = true;
		Ctx.bReplacementAllowed = true;
		Ctx.bGroupPresent = true;
		Ctx.AliveCount = Alive;
		Ctx.RosterCap = RTSSupply::ReinforcementRosterCap;
		Ctx.bBusy = false;
		Ctx.bInAssemblyArea = true;
		Ctx.bReinforcementUsed = Snapshot.bReinforcementUsed;
		Status.AliveCount = Alive;
		Status.RosterCap = Ctx.RosterCap;
	}

	const ERTSSupplyRequestResult Result = RTSSupply::EvaluateRequest(Ctx, bReinforcement);
	if (Result != ERTSSupplyRequestResult::Ok)
	{
		Status.Notice = RTSSupply::DescribeReject(Result, Status.Cost, Snapshot.Balance, Status.AliveCount, Status.RosterCap);
	}
	if (OutStatus)
	{
		*OutStatus = Status;
	}
	return Result;
}

ERTSSupplyRequestResult URTSCombatSimulation::EvaluateSupplyReplacementFromSnapshot(const FRTSSupplySnapshot& Snapshot, FName GroupKey, FRTSSupplyRequestStatus* OutStatus) const
{
	return EvaluateSupplyRequestFromSnapshot(Snapshot, GroupKey, false, OutStatus);
}

ERTSSupplyRequestResult URTSCombatSimulation::EvaluateSupplyReinforcementFromSnapshot(const FRTSSupplySnapshot& Snapshot, FRTSSupplyRequestStatus* OutStatus) const
{
	const FName GroupKey = Snapshot.ReinforcementGroupKey.IsNone() ? RTSSupply::ReinforcementGroup() : Snapshot.ReinforcementGroupKey;
	return EvaluateSupplyRequestFromSnapshot(Snapshot, GroupKey, true, OutStatus);
}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
static void RunRTSSupplyProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSSupplyProbe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSSupplyProbe")));
	};

	// 1. Pure constants and group rules.
	{
		RTSSupply::FGroupRule G1;
		RTSSupply::FGroupRule G3;
		RTSSupply::FGroupRule G4;
		RTSSupply::FGroupRule G2;
		const FName G1Key(TEXT("P02_Combat_G1"));
		const FName G3Key(TEXT("P02_Combat_G3"));
		const FName G2Key(TEXT("P02_Combat_G2"));
		const bool bRules = RTSSupply::FindGroupRule(G1Key, G1) && G1.RosterCap == 6 && G1.ReplacementCost == 10 && G1.bReplacementAllowed
			&& RTSSupply::FindGroupRule(G3Key, G3) && G3.RosterCap == 6 && G3.ReplacementCost == 10 && G3.bReplacementAllowed
			&& RTSSupply::FindGroupRule(RTSSupply::ReinforcementGroup(), G4) && G4.RosterCap == 3 && G4.ReplacementCost == 10 && G4.bReplacementAllowed
			&& !RTSSupply::FindGroupRule(G2Key, G2)
			&& RTSSupply::ReinforcementGroup() == FName(TEXT("P02_Combat_G4"));
		const bool bConsts = RTSSupply::InitialBalance == 10 && RTSSupply::MaxBalance == 100 && RTSSupply::IncomePerSecond == 2
			&& RTSSupply::ReplacementCost == 10 && RTSSupply::ReinforcementCost == 30 && RTSSupply::ReplacementUnits == 1
			&& RTSSupply::ReinforcementUnits == 3 && RTSSupply::OriginalRosterCap == 6 && RTSSupply::ReinforcementRosterCap == 3
			&& RTSSupply::AssemblyRadiusCm == 1500.0f;
		Expect(TEXT("pure_constants_and_groups"), bRules && bConsts,
			TEXT("initial=10 cap=100 income=2/s replace=10 reinforce=30 G1/G3 cap6 G4 cap3 G4=P02_Combat_G4"));
	}

	// 2. Pure income rate and cap sharing the real AdvanceIncome rule.
	{
		RTSSupply::FIncomeState S;
		const int32 HalfGain = RTSSupply::AdvanceIncome(S, 0.5f, false, true);
		const bool bHalf = HalfGain == 0 && S.Balance == 10 && FMath::IsNearlyEqual(S.Accumulator, 0.5, 1.0e-4);
		const int32 SecondGain = RTSSupply::AdvanceIncome(S, 0.5f, false, true);
		const bool bOneSecond = SecondGain == 2 && S.Balance == 12 && S.TotalEarned == 2;
		int32 TotalGain = SecondGain;
		for (int32 Step = 0; Step < 60; ++Step)
		{
			TotalGain += RTSSupply::AdvanceIncome(S, 1.0f, false, true);
		}
		const bool bCap = S.Balance == 100 && S.TotalEarned == 90 && TotalGain == 90 && FMath::IsNearlyZero(S.Accumulator);
		const int32 CapExtra = RTSSupply::AdvanceIncome(S, 5.0f, false, true);
		const bool bCapStay = CapExtra == 0 && S.Balance == 100 && S.TotalEarned == 90;
		Expect(TEXT("pure_income_rate_and_cap"), bHalf && bOneSecond && bCap && bCapStay,
			FString::Printf(TEXT("half=%.2f oneSec=%d capBalance=%d earned=%d totalGain=%d capExtra=%d"),
				S.Accumulator, SecondGain, S.Balance, S.TotalEarned, TotalGain, CapExtra));
	}

	// 3. Pure freeze (pause/briefing/buffer/terminal flag) and contested/lost reset; vacant owned B still earns.
	{
		RTSSupply::FIncomeState F;
		F.Balance = 50;
		F.Accumulator = 0.4;
		const int32 FrozenGain = RTSSupply::AdvanceIncome(F, 2.0f, true, true);
		const bool bFrozen = FrozenGain == 0 && F.Balance == 50 && FMath::IsNearlyEqual(F.Accumulator, 0.4, 1.0e-4);
		const int32 IneligibleGain = RTSSupply::AdvanceIncome(F, 1.0f, false, false);
		const bool bIneligible = IneligibleGain == 0 && F.Balance == 50 && FMath::IsNearlyZero(F.Accumulator);
		const int32 NegativeGain = RTSSupply::AdvanceIncome(F, -1.0f, false, true);
		const bool bNegative = NegativeGain == 0 && F.Balance == 50;
		const bool bEligibility = RTSSupply::IsIncomeEligible(true, true, false, false)
			&& !RTSSupply::IsIncomeEligible(true, true, true, false)
			&& !RTSSupply::IsIncomeEligible(true, true, false, true)
			&& !RTSSupply::IsIncomeEligible(true, false, false, false)
			&& !RTSSupply::IsIncomeEligible(false, true, false, false);
		Expect(TEXT("pure_income_freeze_and_contest"), bFrozen && bIneligible && bNegative && bEligibility,
			FString::Printf(TEXT("frozenGain=%d frozenAcc=%.2f ineligibleGain=%d negativeGain=%d vacantOwnedEarns=%d"),
				FrozenGain, F.Accumulator, IneligibleGain, NegativeGain, bEligibility ? 1 : 0));
	}

	// 3b. Real income rule: stop clears partial progress, resume needs a full 1s, pause keeps partial progress.
	{
		RTSSupply::FIncomeState S;
		RTSSupply::AdvanceIncome(S, 0.6f, false, true);
		const bool bPartial = S.Balance == 10 && FMath::IsNearlyEqual(S.Accumulator, 0.6, 1.0e-4);
		RTSSupply::AdvanceIncome(S, 0.7f, false, false);
		const bool bCleared = S.Balance == 10 && FMath::IsNearlyZero(S.Accumulator, 1.0e-4);
		RTSSupply::AdvanceIncome(S, 0.9f, false, true);
		const bool bResumeWait = S.Balance == 10 && FMath::IsNearlyEqual(S.Accumulator, 0.9, 1.0e-4);
		const int32 ResumeGain = RTSSupply::AdvanceIncome(S, 0.1f, false, true);
		const bool bResumePaid = ResumeGain == 2 && S.Balance == 12 && FMath::IsNearlyZero(S.Accumulator, 1.0e-4);
		RTSSupply::FIncomeState P;
		RTSSupply::AdvanceIncome(P, 0.4f, false, true);
		const int32 PauseGain = RTSSupply::AdvanceIncome(P, 5.0f, true, true);
		const bool bPauseKept = PauseGain == 0 && P.Balance == 10 && FMath::IsNearlyEqual(P.Accumulator, 0.4, 1.0e-4);
		RTSSupply::AdvanceIncome(P, 0.5f, false, true);
		const bool bPauseResumeWait = P.Balance == 10 && FMath::IsNearlyEqual(P.Accumulator, 0.9, 1.0e-4);
		const int32 PauseResumeGain = RTSSupply::AdvanceIncome(P, 0.1f, false, true);
		const bool bPauseResumePaid = PauseResumeGain == 2 && P.Balance == 12 && FMath::IsNearlyZero(P.Accumulator, 1.0e-4);
		Expect(TEXT("pure_income_stop_resume_and_pause_retain"),
			bPartial && bCleared && bResumeWait && bResumePaid && bPauseKept && bPauseResumeWait && bPauseResumePaid,
			FString::Printf(TEXT("stopClears=%d resumeWait=%d resumeGain=%d pauseKept=%d pauseWait=%d pauseGain=%d"),
				bCleared ? 1 : 0, bResumeWait ? 1 : 0, ResumeGain, bPauseKept ? 1 : 0, bPauseResumeWait ? 1 : 0, PauseResumeGain));
	}

	// 4. Pure request rules: freeze, B control, funds, full roster, group/state invalid conditions.
	{
		using R = ERTSSupplyRequestResult;
		const auto Valid = []()
		{
			RTSSupply::FRequestContext C;
			C.Balance = 10;
			C.AliveCount = 5;
			C.RosterCap = 6;
			return C;
		};
		RTSSupply::FRequestContext C = Valid();
		const bool bOkBasic = RTSSupply::EvaluateRequest(C, false) == R::Ok;
		C = Valid(); C.AliveCount = 1;
		const bool bOkOneAlive = RTSSupply::EvaluateRequest(C, false) == R::Ok;
		C = Valid(); C.bEnabled = false;
		const bool bDisabled = RTSSupply::EvaluateRequest(C, false) == R::Disabled;
		C = Valid(); C.bPaused = true;
		const bool bPaused = RTSSupply::EvaluateRequest(C, false) == R::Paused;
		C = Valid(); C.bBriefing = true;
		const bool bBriefing = RTSSupply::EvaluateRequest(C, false) == R::Briefing;
		C = Valid(); C.bBuffer = true;
		const bool bBuffer = RTSSupply::EvaluateRequest(C, false) == R::Buffer;
		C = Valid(); C.bTerminal = true;
		const bool bTerminal = RTSSupply::EvaluateRequest(C, false) == R::Terminal;
		C = Valid(); C.bFriendlyHoldsB = false;
		const bool bNotHolding = RTSSupply::EvaluateRequest(C, false) == R::NotHoldingB;
		C = Valid(); C.bContested = true;
		const bool bContested = RTSSupply::EvaluateRequest(C, false) == R::Contested;
		C = Valid(); C.bEnemyPresent = true;
		const bool bEnemyPresent = RTSSupply::EvaluateRequest(C, false) == R::Contested;
		C = Valid(); C.Balance = 9;
		const bool bFunds = RTSSupply::EvaluateRequest(C, false) == R::InsufficientFunds;
		C = Valid(); C.bGroupValid = false;
		const bool bInvalidGroup = RTSSupply::EvaluateRequest(C, false) == R::InvalidGroup;
		C = Valid(); C.bGroupFriendly = false;
		const bool bNotFriendly = RTSSupply::EvaluateRequest(C, false) == R::NotFriendlyGroup;
		C = Valid(); C.bReplacementAllowed = false;
		const bool bNotAllowed = RTSSupply::EvaluateRequest(C, false) == R::InvalidGroup;
		C = Valid(); C.bGroupPresent = false;
		const bool bMissing = RTSSupply::EvaluateRequest(C, false) == R::NoMembers;
		C = Valid(); C.AliveCount = 0;
		const bool bEmpty = RTSSupply::EvaluateRequest(C, false) == R::NoMembers;
		C = Valid(); C.AliveCount = 6;
		const bool bFull = RTSSupply::EvaluateRequest(C, false) == R::RosterFull;
		C = Valid(); C.bBusy = true;
		const bool bBusy = RTSSupply::EvaluateRequest(C, false) == R::GroupBusy;
		C = Valid(); C.bInAssemblyArea = false;
		const bool bAssembly = RTSSupply::EvaluateRequest(C, false) == R::NotInAssemblyArea;
		const bool bAll = bOkBasic && bOkOneAlive && bDisabled && bPaused && bBriefing && bBuffer && bTerminal && bNotHolding
			&& bContested && bEnemyPresent && bFunds && bInvalidGroup && bNotFriendly && bNotAllowed && bMissing && bEmpty
			&& bFull && bBusy && bAssembly;
		Expect(TEXT("pure_request_rules"), bAll,
			FString::Printf(TEXT("ok=%d okAlive1=%d disabled=%d paused=%d briefing=%d buffer=%d terminal=%d notHoldingB=%d contested=%d enemyPresent=%d funds=%d invalidGroup=%d notFriendly=%d notAllowed=%d missing=%d empty=%d full=%d busy=%d assembly=%d"),
				bOkBasic ? 1 : 0, bOkOneAlive ? 1 : 0, bDisabled ? 1 : 0, bPaused ? 1 : 0, bBriefing ? 1 : 0, bBuffer ? 1 : 0, bTerminal ? 1 : 0,
				bNotHolding ? 1 : 0, bContested ? 1 : 0, bEnemyPresent ? 1 : 0, bFunds ? 1 : 0, bInvalidGroup ? 1 : 0, bNotFriendly ? 1 : 0,
				bNotAllowed ? 1 : 0, bMissing ? 1 : 0, bEmpty ? 1 : 0, bFull ? 1 : 0, bBusy ? 1 : 0, bAssembly ? 1 : 0));
	}

	// 5. Pure reinforcement duplicate / funds / G4 replacement cap rules.
	{
		using R = ERTSSupplyRequestResult;
		RTSSupply::FRequestContext C;
		C.Balance = 30;
		C.AliveCount = 0;
		C.RosterCap = RTSSupply::ReinforcementRosterCap;
		const bool bOk = RTSSupply::EvaluateRequest(C, true) == R::Ok;
		C.Balance = 29;
		const bool bFunds = RTSSupply::EvaluateRequest(C, true) == R::InsufficientFunds;
		C.Balance = 30;
		C.bReinforcementUsed = true;
		const bool bUsed = RTSSupply::EvaluateRequest(C, true) == R::ReinforcementUsed;
		C.Balance = 29;
		const bool bUsedFirst = RTSSupply::EvaluateRequest(C, true) == R::ReinforcementUsed;
		C.bReinforcementUsed = false;
		C.AliveCount = 3;
		const bool bFull = RTSSupply::EvaluateRequest(C, true) == R::RosterFull;
		C.AliveCount = 1;
		const bool bOneAliveFull = RTSSupply::EvaluateRequest(C, true) == R::RosterFull;
		C.AliveCount = 2;
		const bool bTwoAliveFull = RTSSupply::EvaluateRequest(C, true) == R::RosterFull;
		RTSSupply::FRequestContext G4;
		G4.Balance = 10;
		G4.AliveCount = 2;
		G4.RosterCap = 3;
		const bool bG4Ok = RTSSupply::EvaluateRequest(G4, false) == R::Ok;
		G4.AliveCount = 3;
		const bool bG4Full = RTSSupply::EvaluateRequest(G4, false) == R::RosterFull;
		const bool bRoomRule = RTSSupply::HasRosterRoomForPurchase(0, 3, 3)
			&& !RTSSupply::HasRosterRoomForPurchase(1, 3, 3)
			&& !RTSSupply::HasRosterRoomForPurchase(2, 3, 3)
			&& RTSSupply::HasRosterRoomForPurchase(2, 1, 3)
			&& !RTSSupply::HasRosterRoomForPurchase(3, 1, 3)
			&& !RTSSupply::HasRosterRoomForPurchase(0, 0, 3)
			&& !RTSSupply::HasRosterRoomForPurchase(-1, 1, 6)
			&& RTSSupply::HasRosterRoomForPurchase(5, 1, 6)
			&& !RTSSupply::HasRosterRoomForPurchase(6, 1, 6);
		Expect(TEXT("pure_reinforcement_and_g4_cap"), bOk && bFunds && bUsed && bUsedFirst && bFull && bOneAliveFull && bTwoAliveFull && bG4Ok && bG4Full && bRoomRule,
			FString::Printf(TEXT("ok30=%d funds29=%d duplicate=%d duplicateFirst=%d newGroupFull=%d alive1Full=%d alive2Full=%d g4Alive2=%d g4Alive3Full=%d roomRule=%d"),
				bOk ? 1 : 0, bFunds ? 1 : 0, bUsed ? 1 : 0, bUsedFirst ? 1 : 0, bFull ? 1 : 0, bOneAliveFull ? 1 : 0, bTwoAliveFull ? 1 : 0, bG4Ok ? 1 : 0, bG4Full ? 1 : 0, bRoomRule ? 1 : 0));
	}

	// 5b. Pure dynamic friendly roster cap: 12 initially, +3 once G4 reinforcement is used; replacements never raise it.
	{
		const bool bCap = RTSSupply::ComputeFriendlyRosterCap(true, true, false, false) == 12
			&& RTSSupply::ComputeFriendlyRosterCap(true, true, true, true) == 15
			&& RTSSupply::ComputeFriendlyRosterCap(true, true, true, false) == 12
			&& RTSSupply::ComputeFriendlyRosterCap(true, true, false, true) == 12
			&& RTSSupply::ComputeFriendlyRosterCap(true, false, false, false) == 6
			&& RTSSupply::ComputeFriendlyRosterCap(false, false, false, false) == 0;
		Expect(TEXT("pure_friendly_roster_cap"), bCap, TEXT("initial12 usedG4=15 unusedG4=12 noG4=12 g1Only=6 none=0"));
	}

	// 6. Pure unique-key rule: dead historical keys stay occupied and are never reused.
	{
		RTSSupply::FGroupRule G1;
		RTSSupply::FindGroupRule(FName(TEXT("P02_Combat_G1")), G1);
		TArray<FName> Existing;
		Existing.Add(FName(TEXT("P02_G1_01")));
		Existing.Add(FName(TEXT("P02_G1_02")));
		Existing.Add(FName(TEXT("P02_G1_03")));
		const int32 NextG1 = RTSSupply::NextSerialFromExisting(Existing, FString(G1.UnitPrefix));
		const FName NewG1 = RTSSupply::MakeUnitKey(FString(G1.UnitPrefix), NextG1);
		const bool bG1 = NextG1 == 4 && NewG1 == FName(TEXT("P02_G1_04")) && !Existing.Contains(NewG1);
		TArray<FName> Empty;
		const int32 NextG4 = RTSSupply::NextSerialFromExisting(TConstArrayView<FName>(Empty), FString(TEXT("P02_G4")));
		const FName G4A = RTSSupply::MakeUnitKey(TEXT("P02_G4"), NextG4);
		const FName G4B = RTSSupply::MakeUnitKey(TEXT("P02_G4"), NextG4 + 1);
		const FName G4C = RTSSupply::MakeUnitKey(TEXT("P02_G4"), NextG4 + 2);
		const bool bG4 = NextG4 == 1 && G4A == FName(TEXT("P02_G4_01")) && G4A != G4B && G4B != G4C && G4C == FName(TEXT("P02_G4_03"));
		const FName G3Key(TEXT("P02_Combat_G3"));
		const FName G4Key(TEXT("P02_Combat_G4"));
		TArray<FName> ExistingG4;
		ExistingG4.Add(FName(TEXT("P02_G4_02")));
		const bool bRejectExistingKey = !RTSSupply::ValidateNewUnitBatchKeys(ExistingG4, G4Key, TEXT("P02_G4"), 1, 3);
		const bool bRejectOverlapKey = !RTSSupply::ValidateNewUnitBatchKeys(ExistingG4, G4Key, TEXT("P02_G4"), 2, 1);
		const bool bAcceptFreshKeys = RTSSupply::ValidateNewUnitBatchKeys(Existing, G3Key, TEXT("P02_G3"), 4, 1)
			&& RTSSupply::ValidateNewUnitBatchKeys(Empty, G4Key, TEXT("P02_G4"), 1, 3);
		const bool bRejectInvalidBatch = !RTSSupply::ValidateNewUnitBatchKeys(Empty, G4Key, TEXT("P02_G4"), 1, 0)
			&& !RTSSupply::ValidateNewUnitBatchKeys(Empty, NAME_None, TEXT("P02_G4"), 1, 1)
			&& !RTSSupply::ValidateNewUnitBatchKeys(Empty, G4Key, TEXT(""), 1, 1);
		Expect(TEXT("pure_unique_new_keys"), bG1 && bG4 && bRejectExistingKey && bRejectOverlapKey && bAcceptFreshKeys && bRejectInvalidBatch,
			FString::Printf(TEXT("nextG1=%d key=%s nextG4=%d keys=%s,%s,%s rejectExisting=%d rejectOverlap=%d acceptFresh=%d rejectInvalid=%d"), NextG1, *NewG1.ToString(), NextG4, *G4A.ToString(), *G4B.ToString(), *G4C.ToString(), bRejectExistingKey ? 1 : 0, bRejectOverlapKey ? 1 : 0, bAcceptFreshKeys ? 1 : 0, bRejectInvalidBatch ? 1 : 0));
	}

	// 7. Read-only live snapshot invariants (never mutates the match).
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bLiveOk = false;
		FString Detail = TEXT("no simulation");
		FRTSSupplySnapshot Snap;
		if (Simulation)
		{
			Snap = Simulation->GetSupplySnapshot();
			const FRTSGarrisonSnapshot Gsnap = Simulation->GetGarrisonSnapshot();
			const FRTSCombatSnapshot Csnap = Simulation->GetSnapshot();
			const bool bIsTestCombat = World && World->GetOutermost()
				&& UWorld::RemovePIEPrefix(World->GetOutermost()->GetName()) == TEXT("/Game/Maps/Test_Combat");
			const bool bEnabledExpected = bIsTestCombat && Simulation->IsCampaignModeEnabled();
			const bool bFrozenExpected = (World && World->IsPaused()) || Simulation->IsCampaignBriefingFrozen()
				|| !Simulation->IsScenarioStarted() || Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing || Csnap.bBufferActive;
			const bool bHoldExpected = Gsnap.bEnabled && Gsnap.Owner == ERTSCaptureOwner::Friendly;
			const bool bContestExpected = Gsnap.bContested || Gsnap.bEnemyPresent;
			const bool bIncomeEligibleExpected = bEnabledExpected && bHoldExpected && !bContestExpected;
			const bool bIncomeActiveExpected = bIncomeEligibleExpected && !bFrozenExpected && Snap.Balance < RTSSupply::MaxBalance;
			const bool bBalanceOk = Snap.Balance >= 0 && Snap.Balance <= RTSSupply::MaxBalance;
			const bool bConstsOk = Snap.InitialBalance == 10 && Snap.MaxBalance == 100 && Snap.IncomePerSecond == 2
				&& Snap.ReplacementCost == 10 && Snap.ReinforcementCost == 30 && Snap.ReplacementUnits == 1 && Snap.ReinforcementUnits == 3
				&& Snap.AssemblyRadius == 1500.0f;
			const bool bExitOk = Snap.ExitLocation.Equals(Gsnap.ExitLocation, 0.01);
			bool bGroupsOk = Snap.Groups.Num() == 3;
			bool bG1Present = false;
			bool bG3Present = false;
			bool bG4Present = false;
			for (const FRTSSupplyGroupSnapshot& Group : Snap.Groups)
			{
				if (Group.bPresent && Group.GroupKey == FName(TEXT("P02_Combat_G1"))) { bG1Present = true; }
				if (Group.bPresent && Group.GroupKey == FName(TEXT("P02_Combat_G3"))) { bG3Present = true; }
				if (Group.bPresent && Group.GroupKey == RTSSupply::ReinforcementGroup()) { bG4Present = true; }
				int32 ExpectedAlive = 0;
				for (const FRTSCombatUnitSnapshot& Unit : Csnap.Units)
				{
					if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Friendly && Unit.GroupKey == Group.GroupKey)
					{
						++ExpectedAlive;
					}
				}
				if (Group.AliveCount != ExpectedAlive || Group.AliveCount > Group.RosterCap)
				{
					bGroupsOk = false;
				}
				if (Group.bReplacementEligible && (!Group.bInAssemblyArea || Snap.bFrozen || !Snap.bFriendlyHoldsB))
				{
					bGroupsOk = false;
				}
				if (Group.GroupKey != FName(TEXT("P02_Combat_G1")) && Group.GroupKey != FName(TEXT("P02_Combat_G3"))
					&& Group.GroupKey != RTSSupply::ReinforcementGroup())
				{
					bGroupsOk = false;
				}
			}
			// P8: registered G5/G6 are an extra establishment outside the original G1/G3/G4 roster (0 on maps without P8).
			int32 P8ExtraEstablishment = 0;
			for (const FRTSCombatUnitSnapshot& Unit : Csnap.Units)
			{
				if (Unit.Faction == ERTSCombatFaction::Friendly && (Unit.GroupKey == FName(TEXT("P02_Combat_G5")) || Unit.GroupKey == FName(TEXT("P02_Combat_G6"))))
				{
					++P8ExtraEstablishment;
				}
			}
			const int32 ExpectedFriendlyTotal = RTSSupply::ComputeFriendlyRosterCap(bG1Present, bG3Present, bG4Present, Snap.bReinforcementUsed) + P8ExtraEstablishment;
			const bool bFriendlyTotalOk = Csnap.FriendlyTotal == ExpectedFriendlyTotal && Csnap.FriendlyAlive <= Csnap.FriendlyTotal;
			bLiveOk = (Snap.bEnabled == bEnabledExpected) && (Snap.bFrozen == bFrozenExpected)
				&& (Snap.bFriendlyHoldsB == bHoldExpected) && (Snap.bContested == bContestExpected)
				&& (Snap.bIncomeEligible == bIncomeEligibleExpected) && (Snap.bIncomeActive == bIncomeActiveExpected)
				&& bBalanceOk && bConstsOk && bExitOk && bGroupsOk && bFriendlyTotalOk && Snap.ReinforcementGroupKey == RTSSupply::ReinforcementGroup();
			Detail = FString::Printf(TEXT("enabled=%d expected=%d frozen=%d expectedFrozen=%d balance=%d/%d holdsB=%d contested=%d incomeEligible=%d incomeActive=%d used=%d groups=%d consts=%d exitOk=%d friendlyTotal=%d expectedTotal=%d friendlyAlive=%d"),
				Snap.bEnabled ? 1 : 0, bEnabledExpected ? 1 : 0, Snap.bFrozen ? 1 : 0, bFrozenExpected ? 1 : 0,
				Snap.Balance, Snap.MaxBalance, Snap.bFriendlyHoldsB ? 1 : 0, Snap.bContested ? 1 : 0,
				Snap.bIncomeEligible ? 1 : 0, Snap.bIncomeActive ? 1 : 0, Snap.bReinforcementUsed ? 1 : 0, Snap.Groups.Num(),
				bConstsOk ? 1 : 0, bExitOk ? 1 : 0, Csnap.FriendlyTotal, ExpectedFriendlyTotal, Csnap.FriendlyAlive);
		}
		Expect(TEXT("live_readonly_invariants"), bLiveOk, Detail);
		if (Simulation)
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(
				TEXT("[RTSSupplyProbe] live enabled=%d frozen=%d holdsB=%d contested=%d incomeEligible=%d incomeActive=%d balance=%d/%d acc=%.2f used=%d failed=%d"),
				Snap.bEnabled ? 1 : 0, Snap.bFrozen ? 1 : 0, Snap.bFriendlyHoldsB ? 1 : 0, Snap.bContested ? 1 : 0,
				Snap.bIncomeEligible ? 1 : 0, Snap.bIncomeActive ? 1 : 0, Snap.Balance, Snap.MaxBalance, Snap.IncomeAccumulator,
				Snap.bReinforcementUsed ? 1 : 0, Snap.bReinforcementUsed && Snap.TotalReinforcements == 0 ? 1 : 0),
				true, true, FLinearColor(0.45f, 0.9f, 1.0f), 8.0f, FName(TEXT("RTSSupplyProbe")));
			for (const FRTSSupplyGroupSnapshot& Group : Snap.Groups)
			{
				UKismetSystemLibrary::PrintString(World, FString::Printf(
					TEXT("[RTSSupplyProbe] group=%s alive=%d cap=%d replacements=%d present=%d assembly=%d dist=%.0f eligible=%d"),
					*Group.GroupKey.ToString(), Group.AliveCount, Group.RosterCap, Group.ReplacementsMade, Group.bPresent ? 1 : 0,
					Group.bInAssemblyArea ? 1 : 0, Group.ExitDistance, Group.bReplacementEligible ? 1 : 0),
					true, true, FLinearColor(0.55f, 0.85f, 1.0f), 8.0f, FName(TEXT("RTSSupplyProbe")));
			}
		}
	}

	// 7b. Read-only HUD prediction: uses real rules, matches live snapshot, repeatable without deducting.
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bPredictionOk = false;
		FString Detail = TEXT("no simulation");
		if (Simulation)
		{
			const FRTSSupplySnapshot Snap = Simulation->GetSupplySnapshot();
			const int32 BalanceBefore = Snap.Balance;
			const int32 IncomeBefore = Snap.TotalIncomeEarned;
			const int32 ReplBefore = Snap.TotalReplacements;
			const int32 ReinfBefore = Snap.TotalReinforcements;
			const float AccBefore = Snap.IncomeAccumulator;
			ERTSSupplyProductionStopReason ExpectedStop = ERTSSupplyProductionStopReason::None;
			if (!Snap.bEnabled) { ExpectedStop = ERTSSupplyProductionStopReason::Disabled; }
			else if (Snap.bFrozen) { ExpectedStop = ERTSSupplyProductionStopReason::Frozen; }
			else if (!Snap.bFriendlyHoldsB) { ExpectedStop = ERTSSupplyProductionStopReason::NotHoldingB; }
			else if (Snap.bContested) { ExpectedStop = ERTSSupplyProductionStopReason::Contested; }
			else if (Snap.Balance >= Snap.MaxBalance) { ExpectedStop = ERTSSupplyProductionStopReason::AtCap; }
			const ERTSSupplyProductionStopReason LiveStop = Simulation->GetSupplyProductionStopReason(Snap);
			const bool bStopOk = LiveStop == ExpectedStop && (Snap.bIncomeActive == (ExpectedStop == ERTSSupplyProductionStopReason::None));
			bool bGroupsOk = Snap.Groups.Num() == 3;
			int32 MatchedGroups = 0;
			for (const FRTSSupplyGroupSnapshot& Group : Snap.Groups)
			{
				FRTSSupplyRequestStatus St;
				const ERTSSupplyRequestResult R1 = Simulation->EvaluateSupplyReplacementFromSnapshot(Snap, Group.GroupKey, &St);
				FRTSSupplyRequestStatus St2;
				const ERTSSupplyRequestResult R2 = Simulation->EvaluateSupplyRequestFromSnapshot(Snap, Group.GroupKey, false, &St2);
				const bool bFields = R1 == R2 && St.Cost == Snap.ReplacementCost && St.Balance == Snap.Balance
					&& St.AliveCount == Group.AliveCount && St.RosterCap == Group.RosterCap
					&& St.bInAssemblyArea == Group.bInAssemblyArea && St.ProductionStopReason == ExpectedStop
					&& St.bBusy == (St.BusyReason != ERTSSupplyGroupBusyReason::None)
					&& (!St.bWaitingDoor || St.bBusy) && (!St.bGarrisoned || St.bBusy);
				const bool bEligibleMatch = (R1 == ERTSSupplyRequestResult::Ok) == Group.bReplacementEligible;
				if (bFields && bEligibleMatch) { ++MatchedGroups; }
				else { bGroupsOk = false; }
			}
			const FRTSSupplyGroupSnapshot* G4Snap = nullptr;
			for (const FRTSSupplyGroupSnapshot& Group : Snap.Groups)
			{
				if (Group.GroupKey == Snap.ReinforcementGroupKey) { G4Snap = &Group; break; }
			}
			const int32 G4Alive = G4Snap ? G4Snap->AliveCount : 0;
			const int32 G4Cap = G4Snap ? G4Snap->RosterCap : RTSSupply::ReinforcementRosterCap;
			RTSSupply::FRequestContext ExpectedReinfCtx;
			ExpectedReinfCtx.bEnabled = Snap.bEnabled;
			ExpectedReinfCtx.bPaused = World ? World->IsPaused() : true;
			ExpectedReinfCtx.bBriefing = Simulation->IsCampaignBriefingFrozen() || Simulation->IsBriefingActive();
			ExpectedReinfCtx.bBuffer = Simulation->GetSnapshot().bBufferActive;
			ExpectedReinfCtx.bTerminal = !Simulation->IsScenarioStarted() || Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing;
			ExpectedReinfCtx.bFriendlyHoldsB = Snap.bFriendlyHoldsB;
			ExpectedReinfCtx.bContested = Snap.bContested;
			ExpectedReinfCtx.bEnemyPresent = false;
			ExpectedReinfCtx.Balance = Snap.Balance;
			ExpectedReinfCtx.bReinforcementUsed = Snap.bReinforcementUsed;
			ExpectedReinfCtx.AliveCount = G4Alive;
			ExpectedReinfCtx.RosterCap = G4Cap;
			const ERTSSupplyRequestResult ExpectedReinf = RTSSupply::EvaluateRequest(ExpectedReinfCtx, true);
			FRTSSupplyRequestStatus ReinfSt;
			const ERTSSupplyRequestResult ReinfResult = Simulation->EvaluateSupplyReinforcementFromSnapshot(Snap, &ReinfSt);
			const ERTSSupplyRequestResult ReinfRepeat = Simulation->EvaluateSupplyRequestFromSnapshot(Snap, Snap.ReinforcementGroupKey, true, nullptr);
			const bool bReinfOk = ReinfResult == ReinfRepeat && ReinfResult == ExpectedReinf
				&& ReinfSt.Cost == Snap.ReinforcementCost && ReinfSt.Balance == Snap.Balance
				&& ReinfSt.AliveCount == G4Alive && ReinfSt.RosterCap == G4Cap
				&& ReinfSt.ProductionStopReason == ExpectedStop;
			const FRTSSupplySnapshot After = Simulation->GetSupplySnapshot();
			const bool bReadOnly = After.Balance == BalanceBefore && After.TotalIncomeEarned == IncomeBefore
				&& After.TotalReplacements == ReplBefore && After.TotalReinforcements == ReinfBefore
				&& After.bReinforcementUsed == Snap.bReinforcementUsed
				&& FMath::IsNearlyEqual(After.IncomeAccumulator, AccBefore, 1.0e-3);
			bPredictionOk = bStopOk && bGroupsOk && bReinfOk && bReadOnly;
			Detail = FString::Printf(TEXT("groupsMatched=%d/%d stopOk=%d stopReason=%d reinfResult=%s expected=%s readOnly=%d"),
				MatchedGroups, Snap.Groups.Num(), bStopOk ? 1 : 0, static_cast<int32>(LiveStop),
				*FString(RTSSupply::ResultName(ReinfResult)), *FString(RTSSupply::ResultName(ExpectedReinf)), bReadOnly ? 1 : 0);
		}
		Expect(TEXT("live_prediction_consistency"), bPredictionOk, Detail);
	}

	// 7c. Live accounting identity: initial + actual income earned - actual replacement/reinforcement spend == balance.
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bAccountingOk = false;
		FString Detail = TEXT("no simulation");
		if (Simulation)
		{
			const FRTSSupplySnapshot Snap = Simulation->GetSupplySnapshot();
			const int32 ReinfHeads = Snap.TotalReinforcements;
			const bool bReinfHeadcountOk = (ReinfHeads == 0 && !Snap.bReinforcementUsed)
				|| (ReinfHeads == Snap.ReinforcementUnits && Snap.bReinforcementUsed);
			const int32 ReinfSpend = (Snap.ReinforcementUnits > 0 ? ReinfHeads / Snap.ReinforcementUnits : 0) * Snap.ReinforcementCost;
			const int32 ReplaceSpend = Snap.TotalReplacements * Snap.ReplacementCost;
			const int32 ExpectedBalance = Snap.InitialBalance + Snap.TotalIncomeEarned - ReplaceSpend - ReinfSpend;
			int32 GroupReplacements = 0;
			for (const FRTSSupplyGroupSnapshot& Group : Snap.Groups) { GroupReplacements += Group.ReplacementsMade; }
			const bool bOkNow = bReinfHeadcountOk && ExpectedBalance == Snap.Balance
				&& Snap.InitialBalance == RTSSupply::InitialBalance && GroupReplacements == Snap.TotalReplacements
				&& Snap.Balance >= 0 && Snap.Balance <= RTSSupply::MaxBalance;
			bAccountingOk = bOkNow;
			Detail = FString::Printf(TEXT("initial=%d earned=%d replacements=%d(cost=%d) reinforcementHeads=%d(cost=%d) expected=%d balance=%d groupReplacements=%d"),
				Snap.InitialBalance, Snap.TotalIncomeEarned, Snap.TotalReplacements, ReplaceSpend, ReinfHeads, ReinfSpend,
				ExpectedBalance, Snap.Balance, GroupReplacements);
		}
		Expect(TEXT("live_balance_accounting"), bAccountingOk, Detail);
	}

	// 8. Read-only live new-soldier group and movement registration audit.
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
		bool bOk = false;
		FString Detail = TEXT("no simulation/movement");
		if (Simulation && Movement)
		{
			const FRTSSupplySnapshot Snap = Simulation->GetSupplySnapshot();
			const FRTSCombatSnapshot Combat = Simulation->GetSnapshot();
			TMap<FName, TSet<FName>> AliveByGroup;
			for (const FRTSCombatUnitSnapshot& Unit : Combat.Units)
			{
				if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Friendly)
				{
					AliveByGroup.FindOrAdd(Unit.GroupKey).Add(Unit.UnitKey);
				}
			}
			const FName ReinfGroup = RTSSupply::ReinforcementGroup();
			RTSSupply::FGroupRule ReinfRule;
			const bool bRuleOk = RTSSupply::FindGroupRule(ReinfGroup, ReinfRule)
				&& ReinfRule.RosterCap == RTSSupply::ReinforcementRosterCap && ReinfRule.UnitPrefix == FString(TEXT("P02_G4"));
			const TSet<FName>* G4Alive = AliveByGroup.Find(ReinfGroup);
			const int32 G4AliveCount = G4Alive ? G4Alive->Num() : 0;
			const TArray<FRTSSquadMemberState> G4Members = Movement->GetMembers(ReinfGroup);
			bool bG4MovementOk = true;
			if (G4AliveCount > 0 && G4Alive)
			{
				bG4MovementOk = G4Members.Num() == G4AliveCount;
				for (const FRTSSquadMemberState& Member : G4Members)
				{
					if (!Member.Actor.IsValid() || !G4Alive->Contains(Member.Key))
					{
						bG4MovementOk = false;
					}
				}
			}
			else
			{
				// No live G4: an empty movement group is only allowed once reinforcement was actually used and all 3 died.
				bG4MovementOk = G4Members.Num() == 0 && (!Movement->HasGroup(ReinfGroup) || Snap.bReinforcementUsed);
			}
			bool bRegisteredOk = true;
			int32 G4SnapAlive = 0;
			for (const FRTSSupplyGroupSnapshot& Group : Snap.Groups)
			{
				const TSet<FName>* AliveSet = AliveByGroup.Find(Group.GroupKey);
				const int32 AliveCount = AliveSet ? AliveSet->Num() : 0;
				if (Group.GroupKey == ReinfGroup) { G4SnapAlive = Group.AliveCount; }
				if (AliveCount != Group.AliveCount || Group.RosterCap <= 0)
				{
					bRegisteredOk = false;
				}
				const TArray<FRTSSquadMemberState> Members = Movement->GetMembers(Group.GroupKey);
				const bool bMovementKnown = Members.Num() > 0 || !Snap.bFrozen;
				if (AliveCount > 0 && bMovementKnown)
				{
					if (Members.Num() != AliveCount)
					{
						bRegisteredOk = false;
					}
					for (const FRTSSquadMemberState& Member : Members)
					{
						if (!Member.Actor.IsValid() || !AliveSet || !AliveSet->Contains(Member.Key))
						{
							bRegisteredOk = false;
						}
					}
				}
			}
			bOk = bRuleOk && bRegisteredOk && bG4MovementOk && G4SnapAlive == G4AliveCount;
			Detail = FString::Printf(TEXT("reinforceGroup=%s rosterCap=%d used=%d g4Alive=%d g4Movement=%d hasG4Group=%d ruleOk=%d registered=%d"),
				*ReinfGroup.ToString(), ReinfRule.RosterCap, Snap.bReinforcementUsed ? 1 : 0, G4AliveCount, G4Members.Num(),
				Movement->HasGroup(ReinfGroup) ? 1 : 0, bRuleOk ? 1 : 0, bRegisteredOk ? 1 : 0);
			UKismetSystemLibrary::PrintString(World, FString::Printf(
				TEXT("[RTSSupplyProbe] newGroup=%s rosterCap=%d used=%d alive=%d movementMembers=%d"),
				*ReinfGroup.ToString(), ReinfRule.RosterCap, Snap.bReinforcementUsed ? 1 : 0, G4AliveCount, G4Members.Num()),
				true, true, FLinearColor(0.55f, 0.85f, 1.0f), 8.0f, FName(TEXT("RTSSupplyProbe")));
		}
		Expect(TEXT("live_new_group_and_movement"), bOk, Detail);
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSSupplyProbe] %s %d/%d checks (pure supply rules + read-only live snapshot/new-group/movement audit; live match untouched)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSSupplyProbe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSSupplyProbe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSSupplyProbeCommand(
	TEXT("RTS.SupplyProbe"),
	TEXT("Run non-shipping pure P7 supply acceptance probe (real income/request rules + read-only live snapshot/group/movement audit)"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSSupplyProbeCommand));
#endif
