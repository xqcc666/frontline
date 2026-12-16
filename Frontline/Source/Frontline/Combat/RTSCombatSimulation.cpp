#include "RTSCombatSimulation.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "../Movement/RTSFormationPlanner.h"
#include "../Squads/RTSSquadMovementSubsystem.h"
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
#include "HAL/IConsoleManager.h"
#include "Kismet/KismetSystemLibrary.h"
#endif

namespace
{
	// Fictional energy-pulse tuning. Adjust these constants to change pacing.
	constexpr float CombatRange = 2600.0f;          // cm
	constexpr float PulseDamage = 12.0f;
	constexpr float FriendlyMaxHealth = 110.0f;
	constexpr float EnemyMaxHealth = 170.0f;
	constexpr float MaxEnergy = 100.0f;
	constexpr float EnergyCostPerPulse = 36.0f;
	constexpr float EnergyRegenPerSecond = 14.0f;
	constexpr float FireIntervalSeconds = 1.2f;
	constexpr float AnchorHeight = 180.0f;
	constexpr int32 MaxRecentEvents = 256;
	constexpr float CoverMoveSpeed = 480.0f;        // cm/s while walking to a reserved cover slot
	constexpr float CoverArrivalRadius = 18.0f;     // cm
	constexpr float CoverProtectRadius = 170.0f;    // slot proximity required for directional protection
	constexpr float CoverLeaveDistance = 260.0f;    // moving farther than this releases the slot
	constexpr float CoverMaxStuckSeconds = 3.0f;

	// Internal enemy squad AI (Test_Combat only, G2 red squad). All state lives on the combat subsystem.
	const FName EnemyAIGroupId(TEXT("P02_Combat_G2"));
	constexpr float EnemyAIDecisionInterval = 0.75f;
	constexpr float EnemyAIOrderCooldown = 1.2f;
	constexpr float EnemyAITargetMemorySeconds = 6.0f;
	constexpr float EnemyAITargetCooldownSeconds = 1.25f;
	constexpr float EnemyAITacticalRadius = 1050.0f;
	constexpr float EnemyAICoverPressureSuppression = 28.0f;
	constexpr float EnemyAICoverIncomingSeconds = 2.5f;
	constexpr float EnemyAICoverCooldownSeconds = 5.0f;
	constexpr float EnemyAICoverApproachOffset = 400.0f;
	constexpr float EnemyAICoverSafetyRadius = 600.0f;
	constexpr float EnemyAICoverReleaseSeconds = 3.5f;
	constexpr float EnemyAICoverHoldSeconds = 2.0f;

	const TCHAR* SquadOrderResultName(ERTSSquadOrderResult Result)
	{
		switch (Result)
		{
		case ERTSSquadOrderResult::Accepted: return TEXT("Accepted");
		case ERTSSquadOrderResult::Queued: return TEXT("Queued");
		case ERTSSquadOrderResult::Arrived: return TEXT("Arrived");
		case ERTSSquadOrderResult::Stopped: return TEXT("Stopped");
		case ERTSSquadOrderResult::TestReceived: return TEXT("TestReceived");
		case ERTSSquadOrderResult::Replaced: return TEXT("Replaced");
		case ERTSSquadOrderResult::Cancelled: return TEXT("Cancelled");
		case ERTSSquadOrderResult::UnknownGroup: return TEXT("UnknownGroup");
		case ERTSSquadOrderResult::NoMembers: return TEXT("NoMembers");
		case ERTSSquadOrderResult::Paused: return TEXT("Paused");
		case ERTSSquadOrderResult::Unsupported: return TEXT("Unsupported");
		case ERTSSquadOrderResult::InvalidTarget: return TEXT("InvalidTarget");
		case ERTSSquadOrderResult::InvalidParameters: return TEXT("InvalidParameters");
		case ERTSSquadOrderResult::StaleSequence: return TEXT("StaleSequence");
		case ERTSSquadOrderResult::Protected: return TEXT("Protected");
		case ERTSSquadOrderResult::QueueFull: return TEXT("QueueFull");
		case ERTSSquadOrderResult::NoSpace: return TEXT("NoSpace");
		case ERTSSquadOrderResult::NoPath: return TEXT("NoPath");
		case ERTSSquadOrderResult::Stalled: return TEXT("Stalled");
		case ERTSSquadOrderResult::TimedOut: return TEXT("TimedOut");
		case ERTSSquadOrderResult::TargetLost: return TEXT("TargetLost");
		case ERTSSquadOrderResult::Terminal: return TEXT("Terminal");
		default: return TEXT("Unknown");
		}
	}
}

bool URTSCombatSimulation::DoesSupportWorldType(EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

void URTSCombatSimulation::Deinitialize()
{
	Units.Reset();
	Squads.Reset();
	EnemyAIStates.Reset();
	RecentEvents.Reset();
	Outcome = ERTSCombatOutcome::Ongoing;
	bScenarioStarted = false;
	bBufferActive = false;
	TotalShotsFired = 0;
	TotalDamageApplied = 0.0f;
	MinEnergyObserved = MaxEnergy;
	RechargeStarts = 0;
	RechargeRecoveries = 0;
	OccludedEnemyPairs = 0;
	ActiveEngagements = 0;
	TotalRetreats = 0;
	TotalRetreatFailures = 0;
	TotalRetreatRecoveries = 0;
	CoverSystem.Reset();
	GroupCoverSegment.Reset();
	CoverFeedbackBaseline.Reset();
	CoverReservations = 0;
	CoverReleases = 0;
	CoverInvalidations = 0;
	CoverMitigatedHits = 0;
	CoverMitigatedDamage = 0.0f;
	Super::Deinitialize();
}

void URTSCombatSimulation::RegisterCombatUnit(ARTSSelectionMember& Actor, FName UnitKey, FName GroupKey, ERTSCombatFaction Faction)
{
	if (Units.ContainsByPredicate([&](const FUnit& Existing) { return Existing.UnitKey == UnitKey; }))
	{
		return;
	}
	FUnit Unit;
	Unit.UnitKey = UnitKey;
	Unit.GroupKey = GroupKey;
	Unit.Faction = Faction;
	Unit.Actor = &Actor;
	Unit.LastLocation = Actor.GetActorLocation();
	Unit.MaxHealth = Faction == ERTSCombatFaction::Enemy ? EnemyMaxHealth : FriendlyMaxHealth;
	Unit.Health = Unit.MaxHealth;
	Unit.MaxEnergy = MaxEnergy;
	Unit.Energy = MaxEnergy;
	Unit.MinEnergySeen = MaxEnergy;
	Units.Add(MoveTemp(Unit));
	EnsureSquad(GroupKey, Faction);
}

void URTSCombatSimulation::StartCombat(float EntryBufferSeconds)
{
	if (bScenarioStarted)
	{
		return;
	}
	bScenarioStarted = true;
	Outcome = ERTSCombatOutcome::Ongoing;
	ElapsedSeconds = 0.0f;
	BufferDuration = FMath::Max(0.0f, EntryBufferSeconds);
	BufferRemaining = BufferDuration;
	bBufferActive = BufferRemaining > 0.0f;
	EventSequence = 0;
	RecentEvents.Reset();
	EnemyAIStates.Reset();
	TotalRetreats = 0;
	TotalRetreatFailures = 0;
	TotalRetreatRecoveries = 0;
	for (TPair<FName, FSquadState>& Pair : Squads)
	{
		FSquadState& Squad = Pair.Value;
		Squad.Suppression = 0.0f;
		Squad.Morale = Tuning.MaxMorale;
		Squad.LastIncomingTime = -10000.0f;
		Squad.LastAppliedSpeedScale = -1.0f;
		Squad.bHighSuppressionNotified = false;
		Squad.bMoraleBrokenNotified = false;
		Squad.bAutoRetreatArmed = true;
		Squad.bRetreating = false;
		Squad.bManualRetreat = false;
		Squad.RetreatPhase = ERTSCombatRetreatPhase::None;
		Squad.RetreatCooldown = 0.0f;
		Squad.SafeSeconds = 0.0f;
		Squad.RallyPoint = FVector::ZeroVector;
		Squad.RetreatOrderSequence = 0;
		Squad.RetreatAttempts = 0;
		Squad.RetreatFailures = 0;
	}
	for (FUnit& Unit : Units)
	{
		Unit.CoverSegmentId = NAME_None;
		Unit.CoverSlotIndex = INDEX_NONE;
		Unit.CoverSlotLocation = FVector::ZeroVector;
		Unit.CoverPath.Reset();
		Unit.CoverWaypoint = 0;
		Unit.bCoverMoving = false;
		Unit.bCoverArrived = false;
		Unit.CoverStuckSeconds = 0.0f;
		Unit.CoverLastIncomingDamageScale = 1.0f;
		Unit.CoverLastIncomingSuppressionScale = 1.0f;
		Unit.CoverProtectedHits = 0;
	}
	CoverReservations = 0;
	CoverReleases = 0;
	CoverInvalidations = 0;
	CoverMitigatedHits = 0;
	CoverMitigatedDamage = 0.0f;
	InitializeCoverSegments();
	EmitEvent(ERTSCombatEventType::ScenarioStart, NAME_None, NAME_None, 0.0f, TEXT("Combat scenario initialized"));
	if (bBufferActive)
	{
		EmitEvent(ERTSCombatEventType::BufferStart, NAME_None, NAME_None, BufferRemaining, TEXT("Entry buffer active"));
	}
}

URTSCombatSimulation::FSquadState* URTSCombatSimulation::FindSquad(FName GroupKey)
{
	return Squads.Find(GroupKey);
}

const URTSCombatSimulation::FSquadState* URTSCombatSimulation::FindSquad(FName GroupKey) const
{
	return Squads.Find(GroupKey);
}

URTSCombatSimulation::FSquadState& URTSCombatSimulation::EnsureSquad(FName GroupKey, ERTSCombatFaction Faction)
{
	if (FSquadState* Existing = Squads.Find(GroupKey))
	{
		return *Existing;
	}
	FSquadState State;
	State.GroupKey = GroupKey;
	State.Faction = Faction;
	State.Morale = Tuning.MaxMorale;
	State.Suppression = 0.0f;
	return Squads.Add(GroupKey, State);
}

int32 URTSCombatSimulation::FindUnitIndexByKey(FName UnitKey) const
{
	if (UnitKey.IsNone())
	{
		return INDEX_NONE;
	}
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		if (Units[Index].UnitKey == UnitKey)
		{
			return Index;
		}
	}
	return INDEX_NONE;
}

int32 URTSCombatSimulation::CountAliveInSquad(FName GroupKey) const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == GroupKey)
		{
			++Count;
		}
	}
	return Count;
}

bool URTSCombatSimulation::IsSquadRetreating(FName GroupKey) const
{
	const FSquadState* Squad = FindSquad(GroupKey);
	return Squad && Squad->bRetreating;
}

float URTSCombatSimulation::GetSquadFireIntervalScale(FName GroupKey) const
{
	const FSquadState* Squad = FindSquad(GroupKey);
	if (!Squad)
	{
		return 1.0f;
	}
	const float Norm = FMath::Clamp(Squad->Suppression / FMath::Max(1.0f, Tuning.MaxSuppression), 0.0f, 1.0f);
	return FMath::Lerp(1.0f, FMath::Max(1.0f, Tuning.MaxFireIntervalScale), Norm);
}

void URTSCombatSimulation::ApplySquadMovementScale(FSquadState& Squad)
{
	if (Squad.Faction != ERTSCombatFaction::Friendly)
	{
		return;
	}
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	if (!Movement)
	{
		return;
	}
	const float Norm = FMath::Clamp(Squad.Suppression / FMath::Max(1.0f, Tuning.MaxSuppression), 0.0f, 1.0f);
	const float MinScale = FMath::Clamp(Tuning.MinSpeedScale, 0.05f, 1.0f);
	const float Scale = FMath::Lerp(1.0f, MinScale, Norm);
	if (!FMath::IsNearlyEqual(Squad.LastAppliedSpeedScale, Scale, 0.001f))
	{
		Movement->SetSquadSpeedScale(Squad.GroupKey, Scale);
		Squad.LastAppliedSpeedScale = Scale;
	}
}

void URTSCombatSimulation::HandleSquadCasualty(FName GroupKey)
{
	FSquadState* Squad = FindSquad(GroupKey);
	if (!Squad)
	{
		return;
	}
	Squad->Suppression = FMath::Clamp(Squad->Suppression + Tuning.SuppressionPerCasualty, 0.0f, Tuning.MaxSuppression);
	Squad->Morale = FMath::Clamp(Squad->Morale - Tuning.MoraleLossPerCasualty, 0.0f, Tuning.MaxMorale);
	Squad->LastIncomingTime = ElapsedSeconds;
	Squad->SafeSeconds = 0.0f;
	ApplySquadMovementScale(*Squad);
	if (CountAliveInSquad(GroupKey) <= 0)
	{
		Squad->bRetreating = false;
		Squad->RetreatPhase = ERTSCombatRetreatPhase::None;
		Squad->RetreatCooldown = 0.0f;
		Squad->SafeSeconds = 0.0f;
	}
}

bool URTSCombatSimulation::IsSquadSafeNow(const FSquadState& Squad) const
{
	for (int32 UnitIndex = 0; UnitIndex < Units.Num(); ++UnitIndex)
	{
		const FUnit& Unit = Units[UnitIndex];
		if (!Unit.bAlive || Unit.GroupKey != Squad.GroupKey)
		{
			continue;
		}
		const FVector SelfLocation = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		for (int32 OtherIndex = 0; OtherIndex < Units.Num(); ++OtherIndex)
		{
			const FUnit& Other = Units[OtherIndex];
			if (!Other.bAlive || Other.Faction == Unit.Faction)
			{
				continue;
			}
			const FVector OtherLocation = Other.Actor.IsValid() ? Other.Actor->GetActorLocation() : Other.LastLocation;
			// Only enemies inside actual combat range that are truly visible count as a threat.
			if (FVector::Dist(SelfLocation, OtherLocation) > CombatRange)
			{
				continue;
			}
			if (HasLineOfSightBetween(UnitIndex, OtherIndex))
			{
				return false;
			}
		}
	}
	return true;
}

bool URTSCombatSimulation::ComputeRallyPoint(const FSquadState& Squad, FVector& OutRally) const
{
	UWorld* World = const_cast<UWorld*>(GetWorld());
	if (!World)
	{
		return false;
	}
	TArray<FName> FriendlyKeys;
	for (const TPair<FName, FSquadState>& Pair : Squads)
	{
		if (Pair.Value.Faction == ERTSCombatFaction::Friendly)
		{
			FriendlyKeys.Add(Pair.Key);
		}
	}
	FriendlyKeys.Sort(FNameLexicalLess());
	int32 Index = FriendlyKeys.IndexOfByKey(Squad.GroupKey);
	if (Index == INDEX_NONE)
	{
		Index = 0;
	}
	const FVector Base = Tuning.FriendlyRallyBase + FVector(-Index * Tuning.RallyGroupSpacing, -Index * Tuning.RallyGroupSpacing, 0.0);
	TArray<FVector, TInlineAllocator<25>> Candidates;
	Candidates.Add(Base);
	for (int32 Ring = 1; Ring <= 3; ++Ring)
	{
		for (int32 Step = 0; Step < 8; ++Step)
		{
			const double Angle = Step * UE_PI / 4.0;
			Candidates.Add(Base + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (Ring * 650.0));
		}
	}
	FVector Centroid = FVector::ZeroVector;
	int32 MemberCount = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == Squad.GroupKey)
		{
			Centroid += Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
			++MemberCount;
		}
	}
	if (MemberCount <= 0)
	{
		return false;
	}
	Centroid /= MemberCount;
	for (const FVector& Candidate : Candidates)
	{
		FVector Ground = FVector::ZeroVector;
		if (!FRTSFormationPlanner::ProjectGround(*World, Candidate, 120.0, Ground)
			|| !FRTSFormationPlanner::IsClear(*World, Ground)
			|| FMath::Abs(Ground.X) > 8500.0 || FMath::Abs(Ground.Y) > 7000.0)
		{
			continue;
		}
		if (FVector::Dist2D(Centroid, Ground) <= 200.0)
		{
			OutRally = Ground;
			return true;
		}
		TArray<FVector> Path;
		if (FRTSFormationPlanner::FindPath(*World, Centroid, Ground, Path))
		{
			OutRally = Ground;
			return true;
		}
	}
	return false;
}

bool URTSCombatSimulation::ComputeEnemyRallyPoint(const FSquadState& Squad, FVector& OutRally) const
{
	UWorld* World = const_cast<UWorld*>(GetWorld());
	if (!World || Squad.Faction != ERTSCombatFaction::Enemy)
	{
		return false;
	}
	TArray<FName> EnemyKeys;
	for (const TPair<FName, FSquadState>& Pair : Squads)
	{
		if (Pair.Value.Faction == ERTSCombatFaction::Enemy)
		{
			EnemyKeys.Add(Pair.Key);
		}
	}
	EnemyKeys.Sort(FNameLexicalLess());
	int32 Index = EnemyKeys.IndexOfByKey(Squad.GroupKey);
	if (Index == INDEX_NONE)
	{
		Index = 0;
	}
	const FVector Base = Tuning.EnemyRallyBase + FVector(0.0, -Index * Tuning.RallyGroupSpacing, 0.0);
	TArray<FVector, TInlineAllocator<25>> Candidates;
	Candidates.Add(Base);
	for (int32 Ring = 1; Ring <= 3; ++Ring)
	{
		for (int32 Step = 0; Step < 8; ++Step)
		{
			const double Angle = Step * UE_PI / 4.0;
			Candidates.Add(Base + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (Ring * 650.0));
		}
	}
	FVector Centroid = FVector::ZeroVector;
	int32 MemberCount = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == Squad.GroupKey)
		{
			Centroid += Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
			++MemberCount;
		}
	}
	if (MemberCount <= 0)
	{
		return false;
	}
	Centroid /= MemberCount;
	// Enemy rally selection only perceives friendlies currently in line of sight, plus unexpired last-seen memory.
	TArray<FVector> PerceivedHostiles;
	for (int32 HostileIndex = 0; HostileIndex < Units.Num(); ++HostileIndex)
	{
		const FUnit& Hostile = Units[HostileIndex];
		if (!Hostile.bAlive || Hostile.Faction != ERTSCombatFaction::Friendly)
		{
			continue;
		}
		const FVector HostileLocation = Hostile.Actor.IsValid() ? Hostile.Actor->GetActorLocation() : Hostile.LastLocation;
		bool bVisible = false;
		for (int32 SelfIndex = 0; SelfIndex < Units.Num(); ++SelfIndex)
		{
			const FUnit& Self = Units[SelfIndex];
			if (!Self.bAlive || Self.GroupKey != Squad.GroupKey)
			{
				continue;
			}
			const FVector SelfLocation = Self.Actor.IsValid() ? Self.Actor->GetActorLocation() : Self.LastLocation;
			if (FVector::Dist(SelfLocation, HostileLocation) <= CombatRange && HasLineOfSightBetween(SelfIndex, HostileIndex))
			{
				bVisible = true;
				break;
			}
		}
		if (bVisible)
		{
			PerceivedHostiles.Add(HostileLocation);
		}
	}
	if (const FEnemyAIState* AIState = EnemyAIStates.Find(Squad.GroupKey))
	{
		if (AIState->bHasTargetMemory && ElapsedSeconds <= AIState->TargetMemoryUntil)
		{
			PerceivedHostiles.Add(AIState->TargetLocation);
		}
	}
	for (const FVector& Candidate : Candidates)
	{
		FVector Ground = FVector::ZeroVector;
		if (!FRTSFormationPlanner::ProjectGround(*World, Candidate, 120.0, Ground)
			|| !FRTSFormationPlanner::IsClear(*World, Ground)
			|| FMath::Abs(Ground.X) > 8500.0 || FMath::Abs(Ground.Y) > 7000.0)
		{
			continue;
		}
		// Independent enemy rally: keep it out of known hostile combat range so recovery can complete.
		bool bSafeFromHostiles = true;
		for (const FVector& HostileLocation : PerceivedHostiles)
		{
			if (FVector::Dist2D(HostileLocation, Ground) <= CombatRange - 100.0f)
			{
				bSafeFromHostiles = false;
				break;
			}
		}
		if (!bSafeFromHostiles)
		{
			continue;
		}
		if (FVector::Dist2D(Centroid, Ground) <= 200.0)
		{
			OutRally = Ground;
			return true;
		}
		TArray<FVector> Path;
		if (FRTSFormationPlanner::FindPath(*World, Centroid, Ground, Path))
		{
			OutRally = Ground;
			return true;
		}
	}
	return false;
}

bool URTSCombatSimulation::BeginRetreatAttempt(FSquadState& Squad, bool bManual)
{
	UWorld* World = GetWorld();
	// Enemy auto-retreat shares the same morale rule, but manual retreat stays friendly-only.
	if (!World || World->IsPaused() || Outcome != ERTSCombatOutcome::Ongoing
		|| (Squad.Faction != ERTSCombatFaction::Friendly && (Squad.Faction != ERTSCombatFaction::Enemy || bManual)))
	{
		return false;
	}
	if (CountAliveInSquad(Squad.GroupKey) <= 0)
	{
		return false;
	}
	ReleaseGroupCover(Squad.GroupKey, TEXT("retreat"));
	URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>();
	const auto Fail = [&](const FString& Reason)
	{
		++Squad.RetreatFailures;
		++TotalRetreatFailures;
		Squad.bRetreating = true;
		Squad.bManualRetreat = bManual;
		Squad.RetreatPhase = ERTSCombatRetreatPhase::RetryCooldown;
		Squad.RetreatCooldown = FMath::Max(0.5f, Tuning.RetreatRetryCooldown);
		EmitEvent(ERTSCombatEventType::RetreatFailed, Squad.GroupKey, NAME_None, Squad.RetreatCooldown, Reason);
	};
	if (!Movement)
	{
		Fail(TEXT("Movement subsystem unavailable"));
		return false;
	}
	FVector Rally = FVector::ZeroVector;
	const bool bRallyFound = Squad.Faction == ERTSCombatFaction::Enemy
		? ComputeEnemyRallyPoint(Squad, Rally) : ComputeRallyPoint(Squad, Rally);
	if (!bRallyFound)
	{
		Fail(TEXT("No reachable rally point"));
		return false;
	}
	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::Retreat;
	Order.Source = bManual ? ERTSSquadOrderSource::Player : ERTSSquadOrderSource::AI;
	Order.Destination = Rally;
	Order.Formation = ERTSFormation::Compact;
	Order.Speed = FMath::Clamp(Tuning.RetreatSpeed, 50.0f, 2000.0f);
	Order.TimeoutSeconds = FMath::Clamp(Tuning.RetreatTimeoutSeconds, 1.0f, 120.0f);
	Order.bInterruptible = false;
	Order.bQueue = false;
	const FRTSSquadFeedback Feedback = Movement->SubmitOrder(Squad.GroupKey, Order);
	if (Feedback.Result == ERTSSquadOrderResult::Accepted || Feedback.Result == ERTSSquadOrderResult::Queued
		|| (Feedback.Result == ERTSSquadOrderResult::Protected && Movement->IsRetreating(Squad.GroupKey)))
	{
		Squad.RallyPoint = Rally;
		Squad.RetreatOrderSequence = (Feedback.Result == ERTSSquadOrderResult::Protected) ? 0 : Feedback.Sequence;
		Squad.bRetreating = true;
		Squad.bManualRetreat = bManual;
		Squad.RetreatPhase = ERTSCombatRetreatPhase::Moving;
		Squad.SafeSeconds = 0.0f;
		++Squad.RetreatAttempts;
		++TotalRetreats;
		EmitEvent(ERTSCombatEventType::RetreatStarted, Squad.GroupKey, NAME_None, Squad.Morale,
			FString::Printf(TEXT("%s retreat to (%.0f,%.0f,%.0f) suppression=%.1f morale=%.1f"),
				bManual ? TEXT("Manual") : TEXT("Auto"), Rally.X, Rally.Y, Rally.Z, Squad.Suppression, Squad.Morale));
		return true;
	}
	Fail(FString::Printf(TEXT("Retreat order rejected code=%d"), int32(Feedback.Result)));
	return false;
}

bool URTSCombatSimulation::ManualRetreat(FName GroupKey)
{
	UWorld* World = GetWorld();
	if (!World || World->IsPaused() || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		return false;
	}
	FSquadState* Squad = FindSquad(GroupKey);
	if (!Squad || Squad->Faction != ERTSCombatFaction::Friendly || CountAliveInSquad(GroupKey) <= 0)
	{
		return false;
	}
	if (Squad->bRetreating && Squad->RetreatPhase != ERTSCombatRetreatPhase::RetryCooldown)
	{
		return true;
	}
	if (Squad->RetreatPhase == ERTSCombatRetreatPhase::RetryCooldown)
	{
		Squad->RetreatCooldown = 0.0f;
	}
	return BeginRetreatAttempt(*Squad, true);
}

int32 URTSCombatSimulation::ManualRetreatAll()
{
	TArray<FName> FriendlyKeys;
	for (const TPair<FName, FSquadState>& Pair : Squads)
	{
		if (Pair.Value.Faction == ERTSCombatFaction::Friendly)
		{
			FriendlyKeys.Add(Pair.Key);
		}
	}
	FriendlyKeys.Sort(FNameLexicalLess());
	int32 Accepted = 0;
	for (FName GroupKey : FriendlyKeys)
	{
		if (ManualRetreat(GroupKey))
		{
			++Accepted;
		}
	}
	return Accepted;
}

float URTSCombatSimulation::ApplyIncomingDamage(FName TargetUnitKey, float RawAmount, FName SourceKey, float DamageMultiplier, float SuppressionMultiplier)
{
	const int32 TargetIndex = FindUnitIndexByKey(TargetUnitKey);
	if (!Units.IsValidIndex(TargetIndex))
	{
		return 0.0f;
	}
	const float ScaledDamage = FMath::Max(0.0f, RawAmount) * FMath::Max(0.0f, DamageMultiplier);
	return ApplyDamage(TargetIndex, ScaledDamage, FindUnitIndexByKey(SourceKey), FMath::Max(0.0f, SuppressionMultiplier));
}

void URTSCombatSimulation::UpdateSquadStates(float Dt)
{
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	for (TPair<FName, FSquadState>& Pair : Squads)
	{
		FSquadState& Squad = Pair.Value;
		for (FUnit& Unit : Units)
		{
			if (Unit.bAlive && Unit.GroupKey == Squad.GroupKey && Unit.Actor.IsValid())
			{
				Unit.LastLocation = Unit.Actor->GetActorLocation();
			}
		}
		Squad.RetreatCooldown = FMath::Max(0.0f, Squad.RetreatCooldown - Dt);
		const float SinceIncoming = ElapsedSeconds - Squad.LastIncomingTime;
		if (SinceIncoming >= Tuning.SuppressionRecoveryDelay)
		{
			Squad.Suppression = FMath::Max(0.0f, Squad.Suppression - FMath::Max(0.0f, Tuning.SuppressionRecoveryPerSecond) * Dt);
		}
		const bool bSafe = IsSquadSafeNow(Squad);
		if (bSafe && SinceIncoming >= Tuning.MoraleRecoveryDelay)
		{
			Squad.Morale = FMath::Min(Tuning.MaxMorale, Squad.Morale + FMath::Max(0.0f, Tuning.MoraleRecoveryPerSecond) * Dt);
		}
		if (!Squad.bHighSuppressionNotified && Squad.Suppression >= Tuning.SuppressionHighThreshold)
		{
			Squad.bHighSuppressionNotified = true;
			EmitEvent(ERTSCombatEventType::SuppressionHigh, Squad.GroupKey, NAME_None, Squad.Suppression,
				FString::Printf(TEXT("Suppression high=%.1f morale=%.1f"), Squad.Suppression, Squad.Morale));
		}
		else if (Squad.bHighSuppressionNotified && Squad.Suppression <= Tuning.SuppressionClearThreshold)
		{
			Squad.bHighSuppressionNotified = false;
			EmitEvent(ERTSCombatEventType::SuppressionCleared, Squad.GroupKey, NAME_None, Squad.Suppression,
				FString::Printf(TEXT("Suppression recovered=%.1f morale=%.1f"), Squad.Suppression, Squad.Morale));
		}
		ApplySquadMovementScale(Squad);
		if (CountAliveInSquad(Squad.GroupKey) <= 0)
		{
			if (Squad.bRetreating || Squad.RetreatPhase != ERTSCombatRetreatPhase::None)
			{
				Squad.bRetreating = false;
				Squad.RetreatPhase = ERTSCombatRetreatPhase::None;
				Squad.RetreatCooldown = 0.0f;
			}
			continue;
		}
		if (Squad.bRetreating)
		{
			if (Squad.RetreatPhase == ERTSCombatRetreatPhase::Moving)
			{
				const bool bStillMoving = Movement && Movement->IsRetreating(Squad.GroupKey);
				if (!bStillMoving)
				{
					ERTSSquadOrderResult FinalResult = ERTSSquadOrderResult::Arrived;
					if (Movement)
					{
						const TArray<FRTSSquadFeedback>& Feedback = Movement->GetRecentFeedback();
						for (int32 Index = Feedback.Num() - 1; Index >= 0; --Index)
						{
							const FRTSSquadFeedback& Entry = Feedback[Index];
							if (Entry.Group != Squad.GroupKey || Entry.Result == ERTSSquadOrderResult::Accepted
								|| Entry.Result == ERTSSquadOrderResult::Queued || Entry.Result == ERTSSquadOrderResult::Replaced)
							{
								continue;
							}
							if (Squad.RetreatOrderSequence != 0 && Entry.Sequence != Squad.RetreatOrderSequence)
							{
								continue;
							}
							FinalResult = Entry.Result;
							break;
						}
					}
					if (FinalResult == ERTSSquadOrderResult::Arrived)
					{
						Squad.RetreatPhase = ERTSCombatRetreatPhase::Recovering;
						Squad.SafeSeconds = 0.0f;
						EmitEvent(ERTSCombatEventType::RetreatArrived, Squad.GroupKey, NAME_None, ElapsedSeconds,
							FString::Printf(TEXT("Rally reached suppression=%.1f morale=%.1f"), Squad.Suppression, Squad.Morale));
					}
					else
					{
						++Squad.RetreatFailures;
						++TotalRetreatFailures;
						Squad.RetreatPhase = ERTSCombatRetreatPhase::RetryCooldown;
						Squad.RetreatCooldown = FMath::Max(0.5f, Tuning.RetreatRetryCooldown);
						EmitEvent(ERTSCombatEventType::RetreatFailed, Squad.GroupKey, NAME_None, Squad.RetreatCooldown,
							FString::Printf(TEXT("Retreat move ended result=%d; retry in %.1fs"), int32(FinalResult), Squad.RetreatCooldown));
					}
				}
			}
			else if (Squad.RetreatPhase == ERTSCombatRetreatPhase::RetryCooldown)
			{
				if (Squad.RetreatCooldown <= 0.0f)
				{
					BeginRetreatAttempt(Squad, Squad.bManualRetreat);
				}
			}
			else if (Squad.RetreatPhase == ERTSCombatRetreatPhase::Recovering)
			{
				Squad.SafeSeconds = bSafe ? Squad.SafeSeconds + Dt : 0.0f;
				if (Squad.SafeSeconds >= Tuning.SafeRecoverySeconds
					&& Squad.Morale >= Tuning.RetreatMoraleRearmThreshold
					&& Squad.Suppression <= Tuning.SuppressionClearThreshold)
				{
					Squad.bRetreating = false;
					Squad.RetreatPhase = ERTSCombatRetreatPhase::None;
					Squad.bAutoRetreatArmed = true;
					Squad.bMoraleBrokenNotified = false;
					Squad.RetreatCooldown = FMath::Max(0.0f, Tuning.RetreatRecoveryCooldown);
					++TotalRetreatRecoveries;
					EmitEvent(ERTSCombatEventType::RetreatRecovered, Squad.GroupKey, NAME_None, Squad.Morale,
						FString::Printf(TEXT("Safe recovery complete suppression=%.1f morale=%.1f"), Squad.Suppression, Squad.Morale));
				}
			}
		}
		else if (Squad.bAutoRetreatArmed && Squad.RetreatCooldown <= 0.0f && Squad.Morale <= Tuning.RetreatMoraleThreshold)
		{
			Squad.bAutoRetreatArmed = false;
			if (!Squad.bMoraleBrokenNotified)
			{
				Squad.bMoraleBrokenNotified = true;
				EmitEvent(ERTSCombatEventType::MoraleBroken, Squad.GroupKey, NAME_None, Squad.Morale,
					FString::Printf(TEXT("Morale below %.0f suppression=%.1f"), Tuning.RetreatMoraleThreshold, Squad.Suppression));
			}
			BeginRetreatAttempt(Squad, false);
		}
	}
}

void URTSCombatSimulation::ClearTerminalRetreatState()
{
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	for (TPair<FName, FSquadState>& Pair : Squads)
	{
		FSquadState& Squad = Pair.Value;
		Squad.bRetreating = false;
		Squad.bManualRetreat = false;
		Squad.RetreatPhase = ERTSCombatRetreatPhase::None;
		Squad.RetreatCooldown = 0.0f;
		Squad.SafeSeconds = 0.0f;
		Squad.RetreatOrderSequence = 0;
		if (Squad.Faction == ERTSCombatFaction::Friendly && Movement)
		{
			Movement->SetSquadSpeedScale(Squad.GroupKey, 1.0f);
			Squad.LastAppliedSpeedScale = 1.0f;
		}
	}
	TArray<FName> CoveredGroups;
	GroupCoverSegment.GetKeys(CoveredGroups);
	for (FName CoveredGroup : CoveredGroups)
	{
		ReleaseGroupCover(CoveredGroup, TEXT("terminal outcome"));
	}
	CoverFeedbackBaseline.Reset();
	EmitEvent(ERTSCombatEventType::Cleanup, NAME_None, NAME_None, 0.0f, TEXT("Terminal cleanup: retreat state cleared and movement scale restored"));
}

void URTSCombatSimulation::EmitEvent(ERTSCombatEventType Type, FName SourceKey, FName TargetKey, float Value, const FString& Text)
{
	FRTSCombatEvent Event;
	Event.TimeSeconds = ElapsedSeconds;
	Event.Sequence = ++EventSequence;
	Event.Type = Type;
	Event.SourceKey = SourceKey;
	Event.TargetKey = TargetKey;
	Event.Value = Value;
	Event.Text = Text;
	if (RecentEvents.Num() >= MaxRecentEvents)
	{
		RecentEvents.RemoveAt(0, 1, EAllowShrinking::No);
	}
	RecentEvents.Add(MoveTemp(Event));
}

FVector URTSCombatSimulation::GetUnitAnchor(int32 UnitIndex) const
{
	if (!Units.IsValidIndex(UnitIndex))
	{
		return FVector::ZeroVector;
	}
	const FUnit& Unit = Units[UnitIndex];
	if (const ARTSSelectionMember* Actor = Unit.Actor.Get())
	{
		return Actor->GetActorLocation() + FVector(0.0, 0.0, AnchorHeight);
	}
	return Unit.LastLocation + FVector(0.0, 0.0, AnchorHeight);
}

bool URTSCombatSimulation::HasLineOfSight(const FVector& From, const FVector& To, const AActor* IgnoreA, const AActor* IgnoreB) const
{
	const UWorld* World = GetWorld();
	if (!World)
	{
		return false;
	}
	FCollisionQueryParams Params(SCENE_QUERY_STAT(RTSCombatLos), true);
	if (IgnoreA)
	{
		Params.AddIgnoredActor(IgnoreA);
	}
	if (IgnoreB)
	{
		Params.AddIgnoredActor(IgnoreB);
	}
	FHitResult Hit;
	// WorldStatic excludes member click capsules while walls, containers and structures block.
	return !World->LineTraceSingleByObjectType(Hit, From, To, FCollisionObjectQueryParams(ECC_WorldStatic), Params);
}

bool URTSCombatSimulation::HasLineOfSightBetween(int32 FromIndex, int32 ToIndex) const
{
	if (!Units.IsValidIndex(FromIndex) || !Units.IsValidIndex(ToIndex))
	{
		return false;
	}
	return HasLineOfSight(GetUnitAnchor(FromIndex), GetUnitAnchor(ToIndex), Units[FromIndex].Actor.Get(), Units[ToIndex].Actor.Get());
}

void URTSCombatSimulation::PruneInvalidUnits()
{
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		FUnit& Unit = Units[Index];
		if (!Unit.bAlive)
		{
			continue;
		}
		ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (!Actor || Actor->IsActorBeingDestroyed())
		{
			Unit.bAlive = false;
			Unit.Health = 0.0f;
			Unit.TargetIndex = INDEX_NONE;
			Unit.bRecharging = false;
			ReleaseUnitCover(Index, TEXT("unit invalid"));
			Unit.Actor.Reset();
			HandleSquadCasualty(Unit.GroupKey);
			EmitEvent(ERTSCombatEventType::Cleanup, Unit.UnitKey, NAME_None, 0.0f, TEXT("Weak reference cleared for externally removed unit"));
			EmitEvent(ERTSCombatEventType::UnitDestroyed, Unit.UnitKey, NAME_None, 0.0f, TEXT("Unit removed without active handle"));
			// Remaining units drop stale target indices in RefreshOcclusionAndTargets.
		}
	}
	UpdateOutcome();
}

bool URTSCombatSimulation::GetUnitInfo(FName UnitKey, ERTSCombatFaction& OutFaction, FName& OutGroupKey, bool& bOutAlive, FVector& OutLocation) const
{
	const int32 Index = FindUnitIndexByKey(UnitKey);
	if (!Units.IsValidIndex(Index))
	{
		return false;
	}
	const FUnit& Unit = Units[Index];
	OutFaction = Unit.Faction;
	OutGroupKey = Unit.GroupKey;
	bOutAlive = Unit.bAlive;
	OutLocation = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
	return true;
}

bool URTSCombatSimulation::GetGroupFaction(FName GroupKey, ERTSCombatFaction& OutFaction) const
{
	for (const FUnit& Unit : Units)
	{
		if (Unit.GroupKey == GroupKey)
		{
			OutFaction = Unit.Faction;
			return true;
		}
	}
	return false;
}

bool URTSCombatSimulation::IsSquadEngaged(FName GroupKey) const
{
	if (IsSquadRetreating(GroupKey))
	{
		return false;
	}
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Unit = Units[Index];
		if (!Unit.bAlive || Unit.GroupKey != GroupKey || !Units.IsValidIndex(Unit.TargetIndex))
		{
			continue;
		}
		const FUnit& Target = Units[Unit.TargetIndex];
		if (!Target.bAlive || Target.Faction == Unit.Faction)
		{
			continue;
		}
		const FVector SelfLocation = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		const FVector TargetLocation = Target.Actor.IsValid() ? Target.Actor->GetActorLocation() : Target.LastLocation;
		if (FVector::Dist(SelfLocation, TargetLocation) <= CombatRange && HasLineOfSightBetween(Index, Unit.TargetIndex))
		{
			return true;
		}
	}
	return false;
}

void URTSCombatSimulation::RefreshOcclusionAndTargets(bool bAllowAcquire)
{
	OccludedEnemyPairs = 0;
	ActiveEngagements = 0;
	TMap<FName, FName> ForcedAttackTargets;
	if (UWorld* World = GetWorld())
	{
		if (URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>())
		{
			for (const FUnit& Unit : Units)
			{
				if (ForcedAttackTargets.Contains(Unit.GroupKey))
				{
					continue;
				}
				FRTSSquadOrder ActiveOrder;
				if (Movement->GetActiveOrder(Unit.GroupKey, ActiveOrder)
					&& ActiveOrder.Type == ERTSSquadOrderType::Attack && !ActiveOrder.TargetUnitKey.IsNone())
				{
					ForcedAttackTargets.Add(Unit.GroupKey, ActiveOrder.TargetUnitKey);
				}
			}
		}
	}
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		FUnit& Unit = Units[Index];
		if (!Unit.bAlive)
		{
			continue;
		}
		ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (Actor)
		{
			Unit.LastLocation = Actor->GetActorLocation();
		}

		const bool bWithdrawing = IsSquadRetreating(Unit.GroupKey);
		const FName ForcedKey = ForcedAttackTargets.FindRef(Unit.GroupKey);
		const int32 ForcedIndex = ForcedKey.IsNone() ? INDEX_NONE : FindUnitIndexByKey(ForcedKey);
		const bool bHasForcedEnemy = !ForcedKey.IsNone() && Units.IsValidIndex(ForcedIndex)
			&& Units[ForcedIndex].bAlive && Units[ForcedIndex].Faction != Unit.Faction;
		// Stable target retention: keep current target while it stays alive, in range and visible.
		bool bTargetStillValid = false;
		if (bHasForcedEnemy)
		{
			// Attack order: strictly prefer the designated enemy; close to range/LOS before engaging.
			if (!bWithdrawing && bAllowAcquire
				&& FVector::Dist(Unit.LastLocation, Units[ForcedIndex].LastLocation) <= CombatRange
				&& HasLineOfSightBetween(Index, ForcedIndex))
			{
				if (Unit.TargetIndex != ForcedIndex)
				{
					EmitEvent(ERTSCombatEventType::TargetAcquired, Unit.UnitKey, Units[ForcedIndex].UnitKey,
						static_cast<float>(FVector::Dist(Unit.LastLocation, Units[ForcedIndex].LastLocation)), TEXT("Engaging designated attack target"));
				}
				Unit.TargetIndex = ForcedIndex;
				bTargetStillValid = true;
			}
		}
		else if (!bWithdrawing && Units.IsValidIndex(Unit.TargetIndex) && Units[Unit.TargetIndex].bAlive
			&& Units[Unit.TargetIndex].Faction != Unit.Faction
			&& FVector::Dist(Unit.LastLocation, Units[Unit.TargetIndex].LastLocation) <= CombatRange
			&& HasLineOfSightBetween(Index, Unit.TargetIndex))
		{
			bTargetStillValid = true;
		}
		if (!bTargetStillValid)
		{
			Unit.TargetIndex = INDEX_NONE;
		}

		// Nearest enemy in range (for occlusion telemetry) and nearest visible enemy (for acquisition).
		int32 NearestInRange = INDEX_NONE;
		int32 NearestVisible = INDEX_NONE;
		double NearestInRangeDist = TNumericLimits<double>::Max();
		double NearestVisibleDist = TNumericLimits<double>::Max();
		for (int32 Other = 0; Other < Units.Num(); ++Other)
		{
			const FUnit& Enemy = Units[Other];
			if (!Enemy.bAlive || Enemy.Faction == Unit.Faction)
			{
				continue;
			}
			const double Dist = FVector::Dist(Unit.LastLocation, Enemy.LastLocation);
			if (Dist > CombatRange)
			{
				continue;
			}
			if (Dist < NearestInRangeDist)
			{
				NearestInRangeDist = Dist;
				NearestInRange = Other;
			}
			if (HasLineOfSightBetween(Index, Other) && Dist < NearestVisibleDist)
			{
				NearestVisibleDist = Dist;
				NearestVisible = Other;
			}
		}
		Unit.OccludedThreatKey = (NearestInRange != INDEX_NONE && NearestVisible == INDEX_NONE)
			? Units[NearestInRange].UnitKey : NAME_None;
		Unit.bTargetOccluded = !Unit.OccludedThreatKey.IsNone() && Unit.TargetIndex == INDEX_NONE;
		if (bHasForcedEnemy)
		{
			// Designated target is exclusive while the attack order is active.
		}
		else if (bAllowAcquire && !bWithdrawing && Unit.TargetIndex == INDEX_NONE && NearestVisible != INDEX_NONE)
		{
			Unit.TargetIndex = NearestVisible;
			EmitEvent(ERTSCombatEventType::TargetAcquired, Unit.UnitKey, Units[NearestVisible].UnitKey,
				static_cast<float>(NearestVisibleDist), TEXT("Acquired visible enemy"));
		}
		if (Units.IsValidIndex(Unit.TargetIndex) && Units[Unit.TargetIndex].bAlive)
		{
			++ActiveEngagements;
		}
	}

	// Unordered opposing pairs within range whose line is blocked by world geometry.
	for (int32 A = 0; A < Units.Num(); ++A)
	{
		if (!Units[A].bAlive)
		{
			continue;
		}
		for (int32 B = A + 1; B < Units.Num(); ++B)
		{
			if (!Units[B].bAlive || Units[A].Faction == Units[B].Faction)
			{
				continue;
			}
			if (FVector::Dist(Units[A].LastLocation, Units[B].LastLocation) > CombatRange)
			{
				continue;
			}
			if (!HasLineOfSightBetween(A, B))
			{
				++OccludedEnemyPairs;
			}
		}
	}
}

void URTSCombatSimulation::FirePulse(int32 AttackerIndex, int32 TargetIndex)
{
	if (!Units.IsValidIndex(AttackerIndex) || !Units.IsValidIndex(TargetIndex))
	{
		return;
	}
	FUnit& Attacker = Units[AttackerIndex];
	if (!Attacker.bAlive || Attacker.TargetIndex != TargetIndex || Outcome != ERTSCombatOutcome::Ongoing || IsSquadRetreating(Attacker.GroupKey))
	{
		return;
	}
	if (Attacker.FireCooldown > 0.0f || Attacker.Energy < EnergyCostPerPulse)
	{
		return;
	}
	if (FVector::Dist(Attacker.LastLocation, Units[TargetIndex].LastLocation) > CombatRange || !HasLineOfSightBetween(AttackerIndex, TargetIndex))
	{
		return;
	}

	Attacker.Energy = FMath::Max(0.0f, Attacker.Energy - EnergyCostPerPulse);
	Attacker.FireCooldown = FireIntervalSeconds * GetSquadFireIntervalScale(Attacker.GroupKey);
	++Attacker.ShotsFired;
	++TotalShotsFired;
	Attacker.MinEnergySeen = FMath::Min(Attacker.MinEnergySeen, Attacker.Energy);
	MinEnergyObserved = FMath::Min(MinEnergyObserved, Attacker.Energy);
	if (ARTSSelectionMember* Actor = Attacker.Actor.Get())
	{
		Actor->NotifyCombatShot();
	}
	const FString PulseText = FString::Printf(TEXT("Energy pulse fired energy=%.1f"), Attacker.Energy);
	EmitEvent(ERTSCombatEventType::FirePulse, Attacker.UnitKey, Units[TargetIndex].UnitKey, PulseDamage, PulseText);
	if (Attacker.Energy < EnergyCostPerPulse && !Attacker.bRecharging)
	{
		Attacker.bRecharging = true;
		++RechargeStarts;
		EmitEvent(ERTSCombatEventType::EnergyDepleted, Attacker.UnitKey, NAME_None, Attacker.Energy,
			TEXT("Energy below pulse cost; recharging"));
	}
	ApplyDamage(TargetIndex, PulseDamage, AttackerIndex);
}

float URTSCombatSimulation::ApplyDamage(int32 TargetIndex, float Amount, int32 SourceIndex, float SuppressionMultiplier)
{
	if (!Units.IsValidIndex(TargetIndex) || Amount <= 0.0f)
	{
		return 0.0f;
	}
	FUnit& Target = Units[TargetIndex];
	if (!Target.bAlive)
	{
		return 0.0f;
	}
	const FVector TargetLocation = Target.Actor.IsValid() ? Target.Actor->GetActorLocation() : Target.LastLocation;
	float CoverDamageScale = 1.0f;
	float CoverSuppressionScale = 1.0f;
	bool bCoverProtected = false;
	ComputeCoverProtection(Target, TargetLocation, SourceIndex, CoverDamageScale, CoverSuppressionScale, bCoverProtected);
	const float RawDamage = FMath::Max(0.0f, Amount);
	const float FinalDamage = RawDamage * CoverDamageScale;
	Target.CoverLastIncomingDamageScale = CoverDamageScale;
	Target.CoverLastIncomingSuppressionScale = CoverSuppressionScale;
	if (bCoverProtected)
	{
		++Target.CoverProtectedHits;
		++CoverMitigatedHits;
		CoverMitigatedDamage += RawDamage - FinalDamage;
	}
	if (FSquadState* Squad = FindSquad(Target.GroupKey))
	{
		const float PressureScale = FMath::Max(0.0f, SuppressionMultiplier) * CoverSuppressionScale;
		Squad->Suppression = FMath::Clamp(Squad->Suppression + FMath::Max(0.0f, Tuning.SuppressionPerPulseHit) * PressureScale, 0.0f, Tuning.MaxSuppression);
		// Fictional tuning: ordinary pulse morale loss is one quarter of base (8 -> 2), scaled once by existing pressure.
		Squad->Morale = FMath::Clamp(Squad->Morale - FMath::Max(0.0f, Tuning.MoraleLossPerPulseHit) * 0.25f * PressureScale, 0.0f, Tuning.MaxMorale);
		Squad->LastIncomingTime = ElapsedSeconds;
		Squad->SafeSeconds = 0.0f;
		ApplySquadMovementScale(*Squad);
	}
	const float Applied = FMath::Min(Target.Health, FinalDamage);
	Target.Health = FMath::Max(0.0f, Target.Health - Applied);
	TotalDamageApplied += Applied;
	if (ARTSSelectionMember* TargetActor = Target.Actor.Get())
	{
		TargetActor->NotifyCombatHit();
	}
	EmitEvent(ERTSCombatEventType::DamageApplied,
		Units.IsValidIndex(SourceIndex) ? Units[SourceIndex].UnitKey : NAME_None,
		Target.UnitKey, Applied, FString::Printf(TEXT("Health %.1f -> %.1f cover=%.2fx%.2f%s"),
			Target.Health + Applied, Target.Health, CoverDamageScale, CoverSuppressionScale,
			bCoverProtected ? TEXT(" protected") : TEXT("")));
	if (Target.Health <= 0.0f)
	{
		KillUnit(TargetIndex, SourceIndex);
	}
	return Applied;
}

void URTSCombatSimulation::KillUnit(int32 UnitIndex, int32 SourceIndex)
{
	if (!Units.IsValidIndex(UnitIndex))
	{
		return;
	}
	FUnit& Unit = Units[UnitIndex];
	if (!Unit.bAlive)
	{
		return;
	}
	Unit.bAlive = false;
	Unit.Health = 0.0f;
	Unit.TargetIndex = INDEX_NONE;
	Unit.bRecharging = false;
	Unit.bTargetOccluded = false;
	ReleaseUnitCover(UnitIndex, TEXT("unit destroyed"));
	const FName UnitKey = Unit.UnitKey;
	const FName GroupKey = Unit.GroupKey;
	const FString FromKey = Units.IsValidIndex(SourceIndex) ? Units[SourceIndex].UnitKey.ToString() : TEXT("Environment");
	if (ARTSSelectionMember* Actor = Unit.Actor.Get())
	{
		Actor->SetCombatAlive(false);
		Actor->Destroy();
	}
	Unit.Actor.Reset();
	HandleSquadCasualty(GroupKey);
	EmitEvent(ERTSCombatEventType::UnitDestroyed, UnitKey, NAME_None, 0.0f,
		FString::Printf(TEXT("Destroyed by %s"), *FromKey));
	UpdateOutcome();
}

void URTSCombatSimulation::UpdateOutcome()
{
	int32 FriendlyAlive = 0;
	int32 EnemyAlive = 0;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		if (Unit.Faction == ERTSCombatFaction::Friendly)
		{
			++FriendlyAlive;
		}
		else
		{
			++EnemyAlive;
		}
	}
	ERTSCombatOutcome NewOutcome = ERTSCombatOutcome::Ongoing;
	if (FriendlyAlive == 0 && EnemyAlive == 0)
	{
		NewOutcome = ERTSCombatOutcome::Draw;
	}
	else if (EnemyAlive == 0 && FriendlyAlive > 0)
	{
		NewOutcome = ERTSCombatOutcome::FriendlyVictory;
	}
	else if (FriendlyAlive == 0 && EnemyAlive > 0)
	{
		NewOutcome = ERTSCombatOutcome::EnemyVictory;
	}
	if (NewOutcome == Outcome)
	{
		return;
	}
	if (NewOutcome != ERTSCombatOutcome::Ongoing)
	{
		// Stop any leftover AI movement order before the terminal outcome blocks new orders.
		StopEnemyAIMovement(TEXT("terminal outcome"));
	}
	Outcome = NewOutcome;
	if (Outcome != ERTSCombatOutcome::Ongoing)
	{
		// Terminal settlement: clear only current-target/engagement state; keep cumulative stats and event history.
		for (FUnit& Unit : Units)
		{
			Unit.TargetIndex = INDEX_NONE;
			Unit.bTargetOccluded = false;
			Unit.OccludedThreatKey = NAME_None;
		}
		ActiveEngagements = 0;
		OccludedEnemyPairs = 0;
		ClearTerminalRetreatState();
	}
	switch (Outcome)
	{
	case ERTSCombatOutcome::FriendlyVictory:
		EmitEvent(ERTSCombatEventType::Victory, NAME_None, NAME_None, static_cast<float>(FriendlyAlive), TEXT("All enemies neutralized"));
		break;
	case ERTSCombatOutcome::EnemyVictory:
		EmitEvent(ERTSCombatEventType::Defeat, NAME_None, NAME_None, static_cast<float>(EnemyAlive), TEXT("All friendly units neutralized"));
		break;
	case ERTSCombatOutcome::Draw:
		EmitEvent(ERTSCombatEventType::Draw, NAME_None, NAME_None, 0.0f, TEXT("Both sides neutralized"));
		break;
	default:
		break;
	}
}

void URTSCombatSimulation::InitializeCoverSegments()
{
	CoverSystem.Reset();
	GroupCoverSegment.Reset();
	CoverFeedbackBaseline.Reset();
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	auto FindAnchor = [World](FName ActorName) -> AActor*
	{
		if (ActorName.IsNone())
		{
			return nullptr;
		}
		const FString Wanted = ActorName.ToString();
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (It->GetName() == Wanted)
			{
				return *It;
			}
		}
		return nullptr;
	};
	auto AddSegment = [this, &FindAnchor](const FRTSCoverSegmentDef& Def)
	{
		CoverSystem.RegisterSegment(Def);
		const int32 Index = CoverSystem.FindSegmentIndex(Def.SegmentId);
		CoverSystem.SetAnchor(Index, FindAnchor(Def.AnchorActorName));
	};

	// Hand-authored cover segments aligned to the existing Test_Combat walls/props.
	// Wall_Main: center (-1186.5,-63.7), yaw -60.26 deg, half length 450 cm; walls stay untouched.
	const double WallYaw = FMath::DegreesToRadians(-60.26);
	const FVector WallTangent(FMath::Cos(WallYaw), FMath::Sin(WallYaw), 0.0);
	const FVector WallNormal(-WallTangent.Y, WallTangent.X, 0.0);
	const FVector WallCenter(-1186.5, -63.7, 0.0);
	const FVector WallStart = WallCenter - WallTangent * 450.0;
	const FVector WallEnd = WallCenter + WallTangent * 450.0;
	{
		FRTSCoverSegmentDef Def;
		Def.SegmentId = FName(TEXT("Wall_Main_E"));
		Def.AnchorActorName = FName(TEXT("Wall_Main"));
		Def.Kind = ERTSCoverKind::HighWall;
		Def.Start = WallStart;
		Def.End = WallEnd;
		Def.ProtectNormal = WallNormal;
		Def.SlotOffset = 210.0f;
		Def.SlotSpacing = 300.0f;
		Def.Capacity = 3;
		Def.DamageScale = 0.45f;
		Def.SuppressionScale = 0.40f;
		AddSegment(Def);
	}
	{
		FRTSCoverSegmentDef Def;
		Def.SegmentId = FName(TEXT("Wall_Main_W"));
		Def.AnchorActorName = FName(TEXT("Wall_Main"));
		Def.Kind = ERTSCoverKind::HighWall;
		Def.Start = WallStart;
		Def.End = WallEnd;
		Def.ProtectNormal = -WallNormal;
		Def.SlotOffset = 210.0f;
		Def.SlotSpacing = 300.0f;
		Def.Capacity = 3;
		Def.DamageScale = 0.45f;
		Def.SuppressionScale = 0.40f;
		AddSegment(Def);
	}
	{
		// Container_Azure_A south face (bounds x[-3060,-2540], y[-2415,-2185]).
		FRTSCoverSegmentDef Def;
		Def.SegmentId = FName(TEXT("Container_Azure_A_S"));
		Def.AnchorActorName = FName(TEXT("Container_Azure_A"));
		Def.Kind = ERTSCoverKind::Container;
		Def.Start = FVector(-3030.0, -2415.0, 0.0);
		Def.End = FVector(-2570.0, -2415.0, 0.0);
		Def.ProtectNormal = FVector(0.0, -1.0, 0.0);
		Def.SlotOffset = 185.0f;
		Def.SlotSpacing = 280.0f;
		Def.Capacity = 2;
		Def.DamageScale = 0.80f;
		Def.SuppressionScale = 0.60f;
		AddSegment(Def);
	}
	{
		// Container_Amber_B south face (bounds x[-3020,-2580], y[-1910,-1690]).
		FRTSCoverSegmentDef Def;
		Def.SegmentId = FName(TEXT("Container_Amber_B_S"));
		Def.AnchorActorName = FName(TEXT("Container_Amber_B"));
		Def.Kind = ERTSCoverKind::Container;
		Def.Start = FVector(-2980.0, -1910.0, 0.0);
		Def.End = FVector(-2620.0, -1910.0, 0.0);
		Def.ProtectNormal = FVector(0.0, -1.0, 0.0);
		Def.SlotOffset = 185.0f;
		Def.SlotSpacing = 280.0f;
		Def.Capacity = 1;
		Def.DamageScale = 0.80f;
		Def.SuppressionScale = 0.60f;
		AddSegment(Def);
	}
	{
		// Tank_Main east face (bounds x[-120,220], y[-1320,-980]).
		FRTSCoverSegmentDef Def;
		Def.SegmentId = FName(TEXT("Tank_Main_E"));
		Def.AnchorActorName = FName(TEXT("Tank_Main"));
		Def.Kind = ERTSCoverKind::VehicleBlock;
		Def.Start = FVector(220.0, -1290.0, 0.0);
		Def.End = FVector(220.0, -1010.0, 0.0);
		Def.ProtectNormal = FVector(1.0, 0.0, 0.0);
		Def.SlotOffset = 185.0f;
		Def.SlotSpacing = 280.0f;
		Def.Capacity = 1;
		Def.DamageScale = 0.45f;
		Def.SuppressionScale = 0.40f;
		AddSegment(Def);
	}
}

void URTSCombatSimulation::EnsureCoverSegments()
{
	if (CoverSystem.NumSegments() == 0)
	{
		InitializeCoverSegments();
	}
}

bool URTSCombatSimulation::TakeCover(FName GroupKey, FName PreferredSegmentId)
{
	return AssignCoverForGroup(GroupKey, PreferredSegmentId);
}

int32 URTSCombatSimulation::TakeCoverAll()
{
	TArray<FName> FriendlyKeys;
	for (const TPair<FName, FSquadState>& Pair : Squads)
	{
		if (Pair.Value.Faction == ERTSCombatFaction::Friendly)
		{
			FriendlyKeys.Add(Pair.Key);
		}
	}
	FriendlyKeys.Sort(FNameLexicalLess());
	int32 Accepted = 0;
	for (FName GroupKey : FriendlyKeys)
	{
		if (AssignCoverForGroup(GroupKey, NAME_None))
		{
			++Accepted;
		}
	}
	return Accepted;
}

bool URTSCombatSimulation::ReleaseCover(FName GroupKey)
{
	// Public cover controls remain player/friendly-only; enemy cover belongs to internal AI.
	if (const FSquadState* Squad = FindSquad(GroupKey))
	{
		if (Squad->Faction == ERTSCombatFaction::Enemy)
		{
			return false;
		}
	}
	const int32 ReservedBefore = CoverSystem.CountGroupReserved(GroupKey);
	ReleaseGroupCover(GroupKey, TEXT("manual release"));
	return ReservedBefore > 0;
}

bool URTSCombatSimulation::SetCoverSegmentEnabled(FName SegmentId, bool bEnabled)
{
	const int32 SegmentIndex = CoverSystem.FindSegmentIndex(SegmentId);
	if (SegmentIndex == INDEX_NONE)
	{
		return false;
	}
	if (!CoverSystem.SetSegmentEnabled(SegmentId, bEnabled))
	{
		return false;
	}
	if (!bEnabled)
	{
		InvalidateCoverSegment(SegmentIndex, TEXT("segment disabled"));
	}
	return true;
}

bool URTSCombatSimulation::IsUnitInCoverNow(const FUnit& Unit) const
{
	if (!Unit.bAlive || Unit.CoverSegmentId.IsNone() || Unit.CoverSlotIndex == INDEX_NONE
		|| Unit.bCoverMoving || !Unit.bCoverArrived)
	{
		return false;
	}
	const int32 SegmentIndex = CoverSystem.FindSegmentIndex(Unit.CoverSegmentId);
	if (SegmentIndex == INDEX_NONE || !CoverSystem.IsSegmentOperational(SegmentIndex))
	{
		return false;
	}
	const FVector Location = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
	return FVector::Dist2D(Location, Unit.CoverSlotLocation) <= CoverProtectRadius
		&& CoverSystem.IsUnitWithinZone(SegmentIndex, Location);
}

bool URTSCombatSimulation::IsUnitInCover(FName UnitKey) const
{
	const int32 UnitIndex = FindUnitIndexByKey(UnitKey);
	return Units.IsValidIndex(UnitIndex) && IsUnitInCoverNow(Units[UnitIndex]);
}

int32 URTSCombatSimulation::CountCoverOccupiedForGroup(FName GroupKey) const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.GroupKey == GroupKey && IsUnitInCoverNow(Unit))
		{
			++Count;
		}
	}
	return Count;
}

FString URTSCombatSimulation::GetCoverSegmentOfGroup(FName GroupKey) const
{
	const FName SegmentId = GroupCoverSegment.FindRef(GroupKey);
	return SegmentId.IsNone() ? FString() : SegmentId.ToString();
}

FVector URTSCombatSimulation::GetCoverAnchorOfGroup(FName GroupKey) const
{
	const int32 SegmentIndex = CoverSystem.FindSegmentIndex(GroupCoverSegment.FindRef(GroupKey));
	const FRTSCoverSegment* Segment = CoverSystem.GetSegment(SegmentIndex);
	if (!Segment)
	{
		return FVector::ZeroVector;
	}
	return Segment->Center + Segment->ProtectNormal * Segment->SlotOffset;
}

int32 URTSCombatSimulation::FindNearestAliveEnemyIndex(int32 UnitIndex) const
{
	if (!Units.IsValidIndex(UnitIndex))
	{
		return INDEX_NONE;
	}
	const FUnit& Self = Units[UnitIndex];
	int32 BestIndex = INDEX_NONE;
	double BestDistance = TNumericLimits<double>::Max();
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Other = Units[Index];
		if (!Other.bAlive || Other.Faction == Self.Faction)
		{
			continue;
		}
		const FVector OtherLocation = Other.Actor.IsValid() ? Other.Actor->GetActorLocation() : Other.LastLocation;
		const double Dist = FVector::DistSquared2D(Self.LastLocation, OtherLocation);
		if (Dist < BestDistance)
		{
			BestDistance = Dist;
			BestIndex = Index;
		}
	}
	return BestIndex;
}

void URTSCombatSimulation::ComputeCoverProtection(const FUnit& Target, const FVector& TargetLocation, int32 SourceIndex,
	float& OutDamageScale, float& OutSuppressionScale, bool& bOutProtected) const
{
	OutDamageScale = 1.0f;
	OutSuppressionScale = 1.0f;
	bOutProtected = false;
	if (Target.CoverSegmentId.IsNone() || Target.CoverSlotIndex == INDEX_NONE || !Target.bCoverArrived)
	{
		return;
	}
	const int32 SegmentIndex = CoverSystem.FindSegmentIndex(Target.CoverSegmentId);
	const FRTSCoverSegment* Segment = CoverSystem.GetSegment(SegmentIndex);
	if (!Segment || !CoverSystem.IsSegmentOperational(SegmentIndex))
	{
		return;
	}
	if (FVector::Dist2D(TargetLocation, Target.CoverSlotLocation) > CoverProtectRadius)
	{
		return;
	}
	if (!Units.IsValidIndex(SourceIndex))
	{
		return;
	}
	const FUnit& Source = Units[SourceIndex];
	const FVector SourceLocation = Source.Actor.IsValid() ? Source.Actor->GetActorLocation() : Source.LastLocation;
	if (!CoverSystem.IsDirectionProtected(SegmentIndex, TargetLocation, SourceLocation))
	{
		return;
	}
	OutDamageScale = Segment->DamageScale;
	OutSuppressionScale = Segment->SuppressionScale;
	bOutProtected = true;
}

bool URTSCombatSimulation::AssignCoverForGroup(FName GroupKey, FName PreferredSegmentId)
{
	return AssignCoverForGroupInternal(GroupKey, PreferredSegmentId, false);
}

bool URTSCombatSimulation::AssignCoverForGroupInternal(FName GroupKey, FName PreferredSegmentId, bool bAllowEnemyAI)
{
	UWorld* World = GetWorld();
	if (!World || World->IsPaused() || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		return false;
	}
	FSquadState* Squad = FindSquad(GroupKey);
	const bool bEnemyAI = bAllowEnemyAI && Squad && Squad->Faction == ERTSCombatFaction::Enemy && GroupKey == EnemyAIGroupId;
	if (!Squad || (!bEnemyAI && Squad->Faction != ERTSCombatFaction::Friendly) || CountAliveInSquad(GroupKey) <= 0 || Squad->bRetreating || IsSquadRetreating(GroupKey))
	{
		return false;
	}
	if (bEnemyAI)
	{
		// Cover occupancy must not mutate members while a squad movement order is still moving them.
		if (URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>())
		{
			FRTSSquadOrder ActiveOrder;
			if (Movement->GetActiveOrder(GroupKey, ActiveOrder))
			{
				return false;
			}
		}
	}
	EnsureCoverSegments();
	ReleaseGroupCover(GroupKey, TEXT("reassigned"));

	TArray<int32> CandidateUnits;
	TArray<FVector> UnitLocations;
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Unit = Units[Index];
		if (!Unit.bAlive || Unit.GroupKey != GroupKey)
		{
			continue;
		}
		CandidateUnits.Add(Index);
		UnitLocations.Add(Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation);
	}
	if (CandidateUnits.IsEmpty())
	{
		return false;
	}
	TArray<FVector> EnemyLocations;
	if (bEnemyAI)
	{
		// Enemy AI cover scoring only sees friendlies with true LOS, plus unexpired last-seen target location.
		for (int32 HostileIndex = 0; HostileIndex < Units.Num(); ++HostileIndex)
		{
			const FUnit& Hostile = Units[HostileIndex];
			if (!Hostile.bAlive || Hostile.Faction == Squad->Faction)
			{
				continue;
			}
			const FVector HostileLocation = Hostile.Actor.IsValid() ? Hostile.Actor->GetActorLocation() : Hostile.LastLocation;
			bool bVisible = false;
			for (int32 SelfIndex = 0; SelfIndex < Units.Num(); ++SelfIndex)
			{
				const FUnit& Self = Units[SelfIndex];
				if (!Self.bAlive || Self.GroupKey != GroupKey)
				{
					continue;
				}
				const FVector SelfLocation = Self.Actor.IsValid() ? Self.Actor->GetActorLocation() : Self.LastLocation;
				if (FVector::Dist(SelfLocation, HostileLocation) <= CombatRange && HasLineOfSightBetween(SelfIndex, HostileIndex))
				{
					bVisible = true;
					break;
				}
			}
			if (bVisible)
			{
				EnemyLocations.Add(HostileLocation);
			}
		}
		if (const FEnemyAIState* AIState = EnemyAIStates.Find(GroupKey))
		{
			if (AIState->bHasTargetMemory && ElapsedSeconds <= AIState->TargetMemoryUntil)
			{
				EnemyLocations.Add(AIState->TargetLocation);
			}
		}
	}
	else
	{
		for (const FUnit& Unit : Units)
		{
			if (Unit.bAlive && Unit.Faction != Squad->Faction)
			{
				EnemyLocations.Add(Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation);
			}
		}
	}

	TArray<int32> CandidateSegments;
	if (!PreferredSegmentId.IsNone())
	{
		const int32 SegmentIndex = CoverSystem.FindSegmentIndex(PreferredSegmentId);
		if (SegmentIndex == INDEX_NONE || !CoverSystem.IsSegmentOperational(SegmentIndex)
			|| CoverSystem.IsSegmentReservedByOtherGroup(SegmentIndex, GroupKey)
			|| CoverSystem.NumFreeSlots(SegmentIndex, GroupKey) <= 0)
		{
			return false;
		}
		CandidateSegments.Add(SegmentIndex);
	}
	else
	{
		struct FScoredSegment
		{
			int32 SegmentIndex = INDEX_NONE;
			int32 Score = 0;
		};
		TArray<FScoredSegment> Scored;
		for (int32 SegmentIndex = 0; SegmentIndex < CoverSystem.NumSegments(); ++SegmentIndex)
		{
			if (!CoverSystem.IsSegmentOperational(SegmentIndex) || CoverSystem.IsSegmentReservedByOtherGroup(SegmentIndex, GroupKey)
				|| CoverSystem.NumFreeSlots(SegmentIndex, GroupKey) <= 0)
			{
				continue;
			}
			const int32 Score = CoverSystem.ScoreSegment(SegmentIndex, GroupKey, UnitLocations, EnemyLocations);
			if (Score >= 0)
			{
				Scored.Add(FScoredSegment{SegmentIndex, Score});
			}
		}
		Scored.Sort([](const FScoredSegment& A, const FScoredSegment& B)
		{
			return A.Score != B.Score ? A.Score < B.Score : A.SegmentIndex < B.SegmentIndex;
		});
		for (const FScoredSegment& Entry : Scored)
		{
			CandidateSegments.Add(Entry.SegmentIndex);
		}
	}

	struct FCoverAssignment
	{
		int32 UnitIndex = INDEX_NONE;
		int32 SlotIndex = INDEX_NONE;
		FVector SlotFeet = FVector::ZeroVector;
		TArray<FVector> Path;
	};

	for (int32 SegmentIndex : CandidateSegments)
	{
		const FRTSCoverSegment* Segment = CoverSystem.GetSegment(SegmentIndex);
		if (!Segment)
		{
			continue;
		}
		const int32 AvailableSlots = CoverSystem.NumFreeSlots(SegmentIndex, GroupKey);
		if (AvailableSlots <= 0)
		{
			continue;
		}
		TArray<int32> UnitOrder = CandidateUnits;
		UnitOrder.Sort([this, Segment](int32 A, int32 B)
		{
			const FVector PosA = Units[A].Actor.IsValid() ? Units[A].Actor->GetActorLocation() : Units[A].LastLocation;
			const FVector PosB = Units[B].Actor.IsValid() ? Units[B].Actor->GetActorLocation() : Units[B].LastLocation;
			return FVector::DistSquared2D(PosA, Segment->Center) < FVector::DistSquared2D(PosB, Segment->Center);
		});
		TArray<bool> SlotTaken;
		SlotTaken.Init(false, Segment->Slots.Num());
		TArray<FCoverAssignment> Assignments;
		for (int32 UnitIndex : UnitOrder)
		{
			if (Assignments.Num() >= AvailableSlots)
			{
				break;
			}
			const FUnit& Unit = Units[UnitIndex];
			const FVector UnitLocation = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
			int32 BestSlot = INDEX_NONE;
			double BestDistance = TNumericLimits<double>::Max();
			for (int32 SlotIndex = 0; SlotIndex < Segment->Slots.Num(); ++SlotIndex)
			{
				if (SlotTaken[SlotIndex] || Segment->Slots[SlotIndex].bReserved)
				{
					continue;
				}
				const double Dist = FVector::DistSquared2D(UnitLocation, Segment->Slots[SlotIndex].Location);
				if (Dist < BestDistance)
				{
					BestDistance = Dist;
					BestSlot = SlotIndex;
				}
			}
			if (BestSlot == INDEX_NONE)
			{
				continue;
			}
			FVector SlotFeet = FVector::ZeroVector;
			if (!FRTSFormationPlanner::ProjectGround(*World, Segment->Slots[BestSlot].Location, 160.0, SlotFeet)
				|| !FRTSFormationPlanner::IsClear(*World, SlotFeet))
			{
				continue;
			}
			TArray<FVector> Path;
			if (!FRTSFormationPlanner::FindPath(*World, UnitLocation, SlotFeet, Path) || Path.IsEmpty())
			{
				continue;
			}
			if (!CoverSystem.ReserveSlot(SegmentIndex, BestSlot, GroupKey, Unit.UnitKey))
			{
				continue;
			}
			SlotTaken[BestSlot] = true;
			FCoverAssignment Assignment;
			Assignment.UnitIndex = UnitIndex;
			Assignment.SlotIndex = BestSlot;
			Assignment.SlotFeet = SlotFeet;
			Assignment.Path = MoveTemp(Path);
			Assignments.Add(MoveTemp(Assignment));
		}
		if (Assignments.IsEmpty())
		{
			continue;
		}
		for (const FCoverAssignment& Assignment : Assignments)
		{
			FUnit& Unit = Units[Assignment.UnitIndex];
			Unit.CoverSegmentId = Segment->SegmentId;
			Unit.CoverSlotIndex = Assignment.SlotIndex;
			Unit.CoverSlotLocation = Assignment.SlotFeet;
			Unit.CoverPath = Assignment.Path;
			Unit.CoverWaypoint = 0;
			Unit.bCoverMoving = true;
			Unit.bCoverArrived = false;
			Unit.CoverStuckSeconds = 0.0f;
		}
		if (URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>())
		{
			if (!bEnemyAI)
			{
				FRTSSquadOrder StopOrder;
				StopOrder.Type = ERTSSquadOrderType::Stop;
				StopOrder.Source = ERTSSquadOrderSource::Player;
				StopOrder.bInterruptible = true;
				StopOrder.bQueue = false;
				Movement->SubmitOrder(GroupKey, StopOrder);
			}
			CoverFeedbackBaseline.Add(GroupKey, Movement->GetRecentFeedback().Num());
		}
		GroupCoverSegment.Add(GroupKey, Segment->SegmentId);
		++CoverReservations;
		EmitEvent(ERTSCombatEventType::CoverReserved, Segment->SegmentId, GroupKey, static_cast<float>(Assignments.Num()),
			FString::Printf(TEXT("slots=%d/%d members=%d kind=%d"), Assignments.Num(), Segment->Capacity, UnitLocations.Num(), int32(Segment->Kind)));
		return true;
	}
	return false;
}

bool URTSCombatSimulation::MoveUnitTowardCover(int32 UnitIndex, float Dt)
{
	if (!Units.IsValidIndex(UnitIndex))
	{
		return false;
	}
	FUnit& Unit = Units[UnitIndex];
	ARTSSelectionMember* Actor = Unit.Actor.Get();
	UWorld* World = GetWorld();
	if (!Actor || !World)
	{
		return false;
	}
	FVector Current = Actor->GetActorLocation();
	const FVector Target = Unit.CoverSlotLocation;
	if (FVector::Dist2D(Current, Target) <= CoverArrivalRadius)
	{
		Unit.LastLocation = Current;
		Unit.CoverStuckSeconds = 0.0f;
		return true;
	}
	if (Unit.CoverPath.IsEmpty() || Unit.CoverWaypoint >= Unit.CoverPath.Num())
	{
		Unit.CoverPath.Reset();
		Unit.CoverPath.Add(Target);
		Unit.CoverWaypoint = 0;
	}
	float Budget = CoverMoveSpeed * FMath::Max(0.0f, Dt);
	int32 Safety = 0;
	bool bMoved = false;
	while (Budget > KINDA_SMALL_NUMBER && Unit.CoverWaypoint < Unit.CoverPath.Num() && Safety++ < 8)
	{
		const FVector Waypoint = Unit.CoverPath[Unit.CoverWaypoint];
		FVector Delta = Waypoint - Current;
		Delta.Z = 0.0;
		const double Distance = Delta.Size();
		if (Distance <= 1.0)
		{
			++Unit.CoverWaypoint;
			continue;
		}
		const double Step = FMath::Min<double>(Budget, Distance);
		const FVector Proposed = Current + (Delta / Distance) * Step;
		FVector Ground = FVector::ZeroVector;
		if (!FRTSFormationPlanner::ProjectGround(*World, Proposed, 80.0, Ground)
			|| !FRTSFormationPlanner::CanStep(*World, Current, Ground))
		{
			Unit.CoverStuckSeconds += FMath::Max(0.0f, Dt);
			return false;
		}
		Actor->SetActorLocation(Ground, false);
		Current = Ground;
		Unit.LastLocation = Current;
		Budget -= static_cast<float>(Step);
		bMoved = true;
		if (FVector::Dist2D(Current, Target) <= CoverArrivalRadius)
		{
			Unit.CoverStuckSeconds = 0.0f;
			Unit.LastLocation = Current;
			return true;
		}
		if (FVector::Dist2D(Current, Waypoint) <= 2.0)
		{
			++Unit.CoverWaypoint;
		}
	}
	if (bMoved)
	{
		Unit.CoverStuckSeconds = 0.0f;
	}
	return FVector::Dist2D(Current, Target) <= CoverArrivalRadius;
}

void URTSCombatSimulation::ReleaseUnitCover(int32 UnitIndex, const FString& Reason)
{
	if (!Units.IsValidIndex(UnitIndex))
	{
		return;
	}
	FUnit& Unit = Units[UnitIndex];
	if (Unit.CoverSegmentId.IsNone() && Unit.CoverSlotIndex == INDEX_NONE)
	{
		return;
	}
	const FName SegmentId = Unit.CoverSegmentId;
	const FName UnitKey = Unit.UnitKey;
	const FName GroupKey = Unit.GroupKey;
	const int32 SlotIndex = Unit.CoverSlotIndex;
	CoverSystem.ReleaseSlotByUnit(GroupKey, UnitKey);
	Unit.CoverSegmentId = NAME_None;
	Unit.CoverSlotIndex = INDEX_NONE;
	Unit.CoverSlotLocation = FVector::ZeroVector;
	Unit.CoverPath.Reset();
	Unit.CoverWaypoint = 0;
	Unit.bCoverMoving = false;
	Unit.bCoverArrived = false;
	Unit.CoverStuckSeconds = 0.0f;
	if (CoverSystem.CountGroupReserved(GroupKey) <= 0)
	{
		GroupCoverSegment.Remove(GroupKey);
		CoverFeedbackBaseline.Remove(GroupKey);
	}
	++CoverReleases;
	EmitEvent(ERTSCombatEventType::CoverReleased, SegmentId, UnitKey, 1.0f,
		FString::Printf(TEXT("slot=%d reason=%s"), SlotIndex, *Reason));
}

void URTSCombatSimulation::ReleaseGroupCover(FName GroupKey, const FString& Reason)
{
	const FName SegmentId = GroupCoverSegment.FindRef(GroupKey);
	TArray<int32> SegmentIndices;
	const int32 Released = CoverSystem.ReleaseGroup(GroupKey, &SegmentIndices);
	int32 ClearedUnits = 0;
	for (FUnit& Unit : Units)
	{
		if (Unit.GroupKey == GroupKey && (!Unit.CoverSegmentId.IsNone() || Unit.CoverSlotIndex != INDEX_NONE))
		{
			Unit.CoverSegmentId = NAME_None;
			Unit.CoverSlotIndex = INDEX_NONE;
			Unit.CoverSlotLocation = FVector::ZeroVector;
			Unit.CoverPath.Reset();
			Unit.CoverWaypoint = 0;
			Unit.bCoverMoving = false;
			Unit.bCoverArrived = false;
			Unit.CoverStuckSeconds = 0.0f;
			++ClearedUnits;
		}
	}
	GroupCoverSegment.Remove(GroupKey);
	CoverFeedbackBaseline.Remove(GroupKey);
	if (Released > 0 || ClearedUnits > 0)
	{
		++CoverReleases;
		EmitEvent(ERTSCombatEventType::CoverReleased, SegmentId, GroupKey, static_cast<float>(Released),
			FString::Printf(TEXT("slots=%d units=%d reason=%s"), Released, ClearedUnits, *Reason));
	}
}

void URTSCombatSimulation::InvalidateCoverSegment(int32 SegmentIndex, const FString& Reason)
{
	const FRTSCoverSegment* Segment = CoverSystem.GetSegment(SegmentIndex);
	if (!Segment)
	{
		return;
	}
	const FName SegmentId = Segment->SegmentId;
	TSet<FName> AffectedGroups;
	int32 ClearedUnits = 0;
	for (FUnit& Unit : Units)
	{
		if (Unit.CoverSegmentId == SegmentId)
		{
			AffectedGroups.Add(Unit.GroupKey);
			Unit.CoverSegmentId = NAME_None;
			Unit.CoverSlotIndex = INDEX_NONE;
			Unit.CoverSlotLocation = FVector::ZeroVector;
			Unit.CoverPath.Reset();
			Unit.CoverWaypoint = 0;
			Unit.bCoverMoving = false;
			Unit.bCoverArrived = false;
			Unit.CoverStuckSeconds = 0.0f;
			++ClearedUnits;
		}
	}
	TArray<FName> ReleasedUnits;
	const int32 ReleasedSlots = CoverSystem.ReleaseSegment(SegmentIndex, &ReleasedUnits);
	TArray<FName> GroupList = AffectedGroups.Array();
	GroupList.Sort(FNameLexicalLess());
	for (FName GroupKey : GroupList)
	{
		GroupCoverSegment.Remove(GroupKey);
		CoverFeedbackBaseline.Remove(GroupKey);
	}
	++CoverInvalidations;
	EmitEvent(ERTSCombatEventType::CoverInvalidated, SegmentId, NAME_None, static_cast<float>(ReleasedSlots),
		FString::Printf(TEXT("slots=%d units=%d reason=%s"), ReleasedSlots, ClearedUnits, *Reason));
	if (ReleasedSlots > 0 || ClearedUnits > 0)
	{
		++CoverReleases;
		EmitEvent(ERTSCombatEventType::CoverReleased, SegmentId, GroupList.IsEmpty() ? NAME_None : GroupList[0], static_cast<float>(ReleasedSlots),
			FString::Printf(TEXT("slots=%d units=%d reason=%s"), ReleasedSlots, ClearedUnits, *Reason));
	}
}

void URTSCombatSimulation::UpdateCoverStates(float Dt)
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	for (int32 SegmentIndex = 0; SegmentIndex < CoverSystem.NumSegments(); ++SegmentIndex)
	{
		if (!CoverSystem.IsSegmentOperational(SegmentIndex) && CoverSystem.NumReservedSlots(SegmentIndex) > 0)
		{
			InvalidateCoverSegment(SegmentIndex, TEXT("segment disabled or wall unavailable"));
		}
	}
	URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (Movement)
	{
		TArray<FName> Groups;
		GroupCoverSegment.GetKeys(Groups);
		for (FName GroupKey : Groups)
		{
			const TArray<FRTSSquadFeedback>& Feedback = Movement->GetRecentFeedback();
			int32 Baseline = CoverFeedbackBaseline.FindRef(GroupKey);
			if (Baseline > Feedback.Num())
			{
				Baseline = 0;
			}
			bool bExternalOrder = false;
			for (int32 Index = Baseline; Index < Feedback.Num(); ++Index)
			{
				const FRTSSquadFeedback& Entry = Feedback[Index];
				if (Entry.Group == GroupKey && (Entry.Result == ERTSSquadOrderResult::Accepted
					|| Entry.Result == ERTSSquadOrderResult::Queued || Entry.Result == ERTSSquadOrderResult::Replaced))
				{
					bExternalOrder = true;
					break;
				}
			}
			CoverFeedbackBaseline.Add(GroupKey, Feedback.Num());
			if (Movement->IsRetreating(GroupKey))
			{
				ReleaseGroupCover(GroupKey, TEXT("retreat"));
				continue;
			}
			if (bExternalOrder)
			{
				bool bAnyMoving = false;
				for (const FUnit& Unit : Units)
				{
					if (Unit.bAlive && Unit.GroupKey == GroupKey && Unit.bCoverMoving)
					{
						bAnyMoving = true;
						break;
					}
				}
				if (bAnyMoving)
				{
					ReleaseGroupCover(GroupKey, TEXT("external move order"));
				}
			}
		}
	}
	for (int32 UnitIndex = 0; UnitIndex < Units.Num(); ++UnitIndex)
	{
		FUnit& Unit = Units[UnitIndex];
		if (Unit.CoverSegmentId.IsNone() && Unit.CoverSlotIndex == INDEX_NONE)
		{
			continue;
		}
		if (!Unit.bAlive)
		{
			ReleaseUnitCover(UnitIndex, TEXT("unit dead"));
			continue;
		}
		ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (!Actor || Actor->IsActorBeingDestroyed())
		{
			ReleaseUnitCover(UnitIndex, TEXT("unit invalid"));
			continue;
		}
		if (IsSquadRetreating(Unit.GroupKey))
		{
			ReleaseGroupCover(Unit.GroupKey, TEXT("retreat"));
			continue;
		}
		const int32 SegmentIndex = CoverSystem.FindSegmentIndex(Unit.CoverSegmentId);
		if (SegmentIndex == INDEX_NONE || !CoverSystem.IsSegmentOperational(SegmentIndex))
		{
			ReleaseUnitCover(UnitIndex, TEXT("cover invalid"));
			continue;
		}
		const FVector Current = Actor->GetActorLocation();
		if (Unit.bCoverMoving)
		{
			if (MoveUnitTowardCover(UnitIndex, Dt))
			{
				Unit.bCoverMoving = false;
				Unit.bCoverArrived = true;
				Unit.CoverStuckSeconds = 0.0f;
				const FVector SlotFeet = Unit.CoverSlotLocation;
				EmitEvent(ERTSCombatEventType::CoverArrived, Unit.CoverSegmentId, Unit.UnitKey, 0.0f,
					FString::Printf(TEXT("slot=%d loc=(%.0f,%.0f,%.0f)"), Unit.CoverSlotIndex, SlotFeet.X, SlotFeet.Y, SlotFeet.Z));
			}
			else if (Unit.CoverStuckSeconds >= CoverMaxStuckSeconds)
			{
				ReleaseUnitCover(UnitIndex, TEXT("blocked moving to cover"));
			}
		}
		else if (Unit.bCoverArrived)
		{
			if (FVector::Dist2D(Current, Unit.CoverSlotLocation) > CoverLeaveDistance || !CoverSystem.IsUnitWithinZone(SegmentIndex, Current))
			{
				ReleaseUnitCover(UnitIndex, TEXT("moved away"));
			}
		}
	}
	for (auto It = GroupCoverSegment.CreateIterator(); It; ++It)
	{
		if (CoverSystem.CountGroupReserved(It.Key()) <= 0)
		{
			CoverFeedbackBaseline.Remove(It.Key());
			It.RemoveCurrent();
		}
	}
}

void URTSCombatSimulation::EmitEnemyAIEvent(FName GroupKey, FName TargetKey, float Value, const FString& Text)
{
	EmitEvent(ERTSCombatEventType::EnemyAIDecision, GroupKey, TargetKey, Value, Text);
}

void URTSCombatSimulation::StopEnemyAIMovement(const TCHAR* Reason)
{
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	const FName GroupKey = EnemyAIGroupId;
	if (Movement)
	{
		FRTSSquadOrder ActiveOrder;
		if (Movement->GetActiveOrder(GroupKey, ActiveOrder))
		{
			FRTSSquadOrder StopOrder;
			StopOrder.Type = ERTSSquadOrderType::Stop;
			StopOrder.Source = ERTSSquadOrderSource::AI;
			StopOrder.bInterruptible = true;
			StopOrder.bQueue = false;
			const FRTSSquadFeedback Fb = Movement->SubmitOrder(GroupKey, StopOrder);
			EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(int32(Fb.Result)),
				FString::Printf(TEXT("[EnemyAI] t=%.2f terminal_stop activeType=%d result=%s reason=%s"), ElapsedSeconds, int32(ActiveOrder.Type), SquadOrderResultName(Fb.Result), Reason));
		}
	}
	EnemyAIStates.Remove(GroupKey);
}

bool URTSCombatSimulation::FindEnemyMoveDestination(const FVector& Desired, const FVector& Centroid, int32 AliveCount,
	const TArray<FVector>& AvoidLocations, float AvoidRadius, FVector& OutDestination) const
{
	UWorld* World = const_cast<UWorld*>(GetWorld());
	if (!World || AliveCount <= 0)
	{
		return false;
	}
	constexpr int32 MaxRings = 5;
	for (int32 CandidateIndex = 0; CandidateIndex <= MaxRings * 8; ++CandidateIndex)
	{
		FVector Candidate = Desired;
		if (CandidateIndex > 0)
		{
			const int32 Ring = 1 + (CandidateIndex - 1) / 8;
			const double Angle = ((CandidateIndex - 1) % 8) * UE_PI / 4.0;
			Candidate = Desired + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (Ring * 280.0);
		}
		if (FMath::Abs(Candidate.X) > 8600.0 || FMath::Abs(Candidate.Y) > 7100.0)
		{
			continue;
		}
		FVector Ground = FVector::ZeroVector;
		if (!FRTSFormationPlanner::ProjectGround(*World, FVector(Candidate.X, Candidate.Y, Centroid.Z + 20.0), 200.0, Ground)
			|| !FRTSFormationPlanner::IsClear(*World, Ground))
		{
			continue;
		}
		bool bAvoidOk = true;
		for (const FVector& Avoid : AvoidLocations)
		{
			if (FVector::Dist2D(Ground, Avoid) < AvoidRadius)
			{
				bAvoidOk = false;
				break;
			}
		}
		if (!bAvoidOk)
		{
			continue;
		}
		FVector Facing = Ground - Centroid;
		Facing.Z = 0.0;
		Facing = Facing.GetSafeNormal2D();
		if (Facing.IsNearlyZero())
		{
			Facing = FVector::ForwardVector;
		}
		const TArray<FVector> Slots = FRTSFormationPlanner::MakeSlots(ERTSFormation::Loose, AliveCount, Ground, Facing);
		if (Slots.Num() != AliveCount)
		{
			continue;
		}
		bool bSlotsOk = true;
		for (FVector Slot : Slots)
		{
			FVector SlotGround = FVector::ZeroVector;
			if (FMath::Abs(Slot.X) > 8800.0 || FMath::Abs(Slot.Y) > 7300.0
				|| !FRTSFormationPlanner::ProjectGround(*World, FVector(Slot.X, Slot.Y, Ground.Z + 20.0), 90.0, SlotGround)
				|| !FRTSFormationPlanner::IsClear(*World, SlotGround)
				|| FMath::Abs(SlotGround.Z - Ground.Z) > FRTSFormationPlanner::MaxStep)
			{
				bSlotsOk = false;
				break;
			}
			for (const FVector& Avoid : AvoidLocations)
			{
				if (FVector::Dist2D(SlotGround, Avoid) < AvoidRadius)
				{
					bSlotsOk = false;
					break;
				}
			}
			if (!bSlotsOk)
			{
				break;
			}
		}
		if (!bSlotsOk)
		{
			continue;
		}
		TArray<FVector> Path;
		if (!FRTSFormationPlanner::FindPath(*World, Centroid, Ground, Path) || Path.IsEmpty())
		{
			continue;
		}
		OutDestination = Ground;
		return true;
	}
	return false;
}

void URTSCombatSimulation::UpdateEnemyAI(float Dt, bool bAllowAcquire)
{
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	if (!World || !Movement || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}
	const FName GroupKey = EnemyAIGroupId;
	FSquadState* Squad = FindSquad(GroupKey);
	if (!Squad || Squad->Faction != ERTSCombatFaction::Enemy || CountAliveInSquad(GroupKey) <= 0)
	{
		EnemyAIStates.Remove(GroupKey);
		return;
	}
	FEnemyAIState& AI = EnemyAIStates.FindOrAdd(GroupKey);

	auto ComputeCentroid = [this, GroupKey](FVector& OutCentroid, int32& OutAlive)
	{
		OutCentroid = FVector::ZeroVector;
		OutAlive = 0;
		for (const FUnit& Unit : Units)
		{
			if (Unit.bAlive && Unit.GroupKey == GroupKey)
			{
				OutCentroid += Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
				++OutAlive;
			}
		}
		if (OutAlive > 0)
		{
			OutCentroid /= OutAlive;
		}
	};
	auto IsHostileVisibleToSquad = [this, GroupKey](int32 HostileIndex) -> bool
	{
		if (!Units.IsValidIndex(HostileIndex))
		{
			return false;
		}
		const FUnit& Hostile = Units[HostileIndex];
		if (!Hostile.bAlive || Hostile.Faction != ERTSCombatFaction::Friendly)
		{
			return false;
		}
		const FVector HostileLocation = Hostile.Actor.IsValid() ? Hostile.Actor->GetActorLocation() : Hostile.LastLocation;
		for (int32 UnitIdx = 0; UnitIdx < Units.Num(); ++UnitIdx)
		{
			const FUnit& Self = Units[UnitIdx];
			if (!Self.bAlive || Self.GroupKey != GroupKey)
			{
				continue;
			}
			const FVector SelfLocation = Self.Actor.IsValid() ? Self.Actor->GetActorLocation() : Self.LastLocation;
			if (FVector::Dist(SelfLocation, HostileLocation) <= CombatRange && HasLineOfSightBetween(UnitIdx, HostileIndex))
			{
				return true;
			}
		}
		return false;
	};

	const bool bRetreating = Squad->bRetreating || Movement->IsRetreating(GroupKey);
	if (bRetreating)
	{
		if (!AI.bWasRetreating)
		{
			AI.bWasRetreating = true;
			AI.bCoverApproach = false;
			AI.bCoverOccupying = false;
			AI.TrackedOrderSequence = 0;
			AI.TrackedOrderKind = 0;
			AI.bHasTargetMemory = false;
			AI.TargetKey = NAME_None;
			AI.TargetMemoryUntil = -1.0f;
			AI.TargetCooldownUntil = ElapsedSeconds + EnemyAITargetCooldownSeconds;
			AI.CoverCooldownUntil = ElapsedSeconds + EnemyAICoverCooldownSeconds;
			EmitEnemyAIEvent(GroupKey, NAME_None, Squad->Morale,
				FString::Printf(TEXT("[EnemyAI] t=%.2f suspend reason=retreating suppression=%.1f morale=%.1f"), ElapsedSeconds, Squad->Suppression, Squad->Morale));
		}
		return;
	}
	if (AI.bWasRetreating)
	{
		AI.bWasRetreating = false;
		AI.bHasTargetMemory = false;
		AI.TargetKey = NAME_None;
		AI.TargetMemoryUntil = -1.0f;
		AI.TargetCooldownUntil = ElapsedSeconds + EnemyAITargetCooldownSeconds;
		AI.NextOrderAllowedTime = ElapsedSeconds + 0.5f;
		AI.CoverCooldownUntil = FMath::Max(AI.CoverCooldownUntil, ElapsedSeconds + 2.0f);
		EmitEnemyAIEvent(GroupKey, NAME_None, Squad->Morale,
			FString::Printf(TEXT("[EnemyAI] t=%.2f resume reason=retreat_recovered suppression=%.1f morale=%.1f"), ElapsedSeconds, Squad->Suppression, Squad->Morale));
	}

	const float Now = ElapsedSeconds;
	AI.DecisionAccumulator += Dt;
	if (AI.DecisionAccumulator < EnemyAIDecisionInterval)
	{
		return;
	}
	AI.DecisionAccumulator = FMath::Max(0.0f, AI.DecisionAccumulator - EnemyAIDecisionInterval);

	FRTSSquadOrder ActiveOrder;
	bool bHasActive = Movement->GetActiveOrder(GroupKey, ActiveOrder);
	bool bOwnOrderActive = bHasActive && AI.TrackedOrderSequence != 0 && ActiveOrder.Sequence == AI.TrackedOrderSequence;

	constexpr float EnemyAIRetryBackoffSeconds = 3.0f;
	constexpr float EnemyAIFailedDestinationAvoidSeconds = 8.0f;
	constexpr float EnemyAIFailedDestinationRadius = 220.0f;
	auto IsDestinationFailure = [](ERTSSquadOrderResult InResult)
	{
		switch (InResult)
		{
		case ERTSSquadOrderResult::NoPath:
		case ERTSSquadOrderResult::Stalled:
		case ERTSSquadOrderResult::TimedOut:
		case ERTSSquadOrderResult::TargetLost:
		case ERTSSquadOrderResult::InvalidTarget:
		case ERTSSquadOrderResult::InvalidParameters:
		case ERTSSquadOrderResult::NoSpace:
		case ERTSSquadOrderResult::UnknownGroup:
		case ERTSSquadOrderResult::NoMembers:
		case ERTSSquadOrderResult::Unsupported:
			return true;
		default:
			return false;
		}
	};
	auto RecordFailedDestination = [&](const FVector& FailedDest)
	{
		AI.TrackedOrderDestination = FailedDest;
		AI.TrackedOrderIssuedTime = Now;
		AI.NextOrderAllowedTime = FMath::Max(AI.NextOrderAllowedTime, Now + EnemyAIRetryBackoffSeconds);
		++AI.OrderCounter;
	};
	auto HasRecentFailedDestination = [&]() -> bool
	{
		return AI.TrackedOrderSequence == 0 && AI.TrackedOrderIssuedTime > -1000.0f
			&& (Now - AI.TrackedOrderIssuedTime) < EnemyAIFailedDestinationAvoidSeconds;
	};

	if (AI.TrackedOrderSequence != 0 && !bOwnOrderActive)
	{
		ERTSSquadOrderResult Result = ERTSSquadOrderResult::Stopped;
		bool bFoundResult = false;
		const TArray<FRTSSquadFeedback>& Feedback = Movement->GetRecentFeedback();
		for (int32 Index = Feedback.Num() - 1; Index >= 0; --Index)
		{
			const FRTSSquadFeedback& Entry = Feedback[Index];
			if (Entry.Group == GroupKey && Entry.Sequence == AI.TrackedOrderSequence
				&& Entry.Result != ERTSSquadOrderResult::Accepted && Entry.Result != ERTSSquadOrderResult::Queued)
			{
				Result = Entry.Result;
				bFoundResult = true;
				break;
			}
		}
		if (!bFoundResult)
		{
			Result = bHasActive ? ERTSSquadOrderResult::Replaced : ERTSSquadOrderResult::Stopped;
		}
		FVector CentroidNow = FVector::ZeroVector;
		int32 AliveNow = 0;
		ComputeCentroid(CentroidNow, AliveNow);
		const double Displacement = FVector::Dist2D(CentroidNow, AI.TrackedOrderStartCentroid);
		const bool bWasCoverApproach = AI.bCoverApproach;
		const FName ApproachSegment = AI.CoverApproachSegment;
		const uint64 FinishedSeq = AI.TrackedOrderSequence;
		const uint8 FinishedKind = AI.TrackedOrderKind;
		const FVector FinishedDestination = AI.TrackedOrderDestination;
		const bool bDestinationFailed = IsDestinationFailure(Result);
		AI.TrackedOrderSequence = 0;
		AI.TrackedOrderKind = 0;
		AI.bCoverApproach = false;
		if (bWasCoverApproach)
		{
			if (Result == ERTSSquadOrderResult::Arrived)
			{
				AI.TrackedOrderDestination = FVector::ZeroVector;
				AI.TrackedOrderIssuedTime = -10000.0f;
				// Approach move has ended: now hand off to the existing cover occupancy system.
				const bool bAssigned = AssignCoverForGroupInternal(GroupKey, ApproachSegment, true);
				AI.CoverCooldownUntil = Now + EnemyAICoverCooldownSeconds;
				if (bAssigned)
				{
					AI.bCoverOccupying = true;
					AI.CoverHoldUntil = Now + EnemyAICoverHoldSeconds;
					AI.LastLoggedCoverOccupied = 0;
					EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(Displacement),
						FString::Printf(TEXT("[EnemyAI] t=%.2f cover_assign result=Accepted seg=%s seq=%llu disp=%.0f"), Now, *ApproachSegment.ToString(), static_cast<unsigned long long>(FinishedSeq), Displacement));
				}
				else
				{
					EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(Displacement),
						FString::Printf(TEXT("[EnemyAI] t=%.2f cover_assign result=Failed seg=%s seq=%llu disp=%.0f reason=no_slot_or_path"), Now, *ApproachSegment.ToString(), static_cast<unsigned long long>(FinishedSeq), Displacement));
				}
			}
			else
			{
				if (bDestinationFailed)
				{
					RecordFailedDestination(FinishedDestination);
				}
				else
				{
					AI.TrackedOrderDestination = FVector::ZeroVector;
					AI.TrackedOrderIssuedTime = -10000.0f;
				}
				AI.CoverCooldownUntil = FMath::Max(AI.CoverCooldownUntil, Now + EnemyAICoverCooldownSeconds);
				EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(Displacement),
					FString::Printf(TEXT("[EnemyAI] t=%.2f cover_abort seg=%s seq=%llu result=%s disp=%.0f backoff=%.1f"), Now, *ApproachSegment.ToString(), static_cast<unsigned long long>(FinishedSeq), SquadOrderResultName(Result), Displacement, bDestinationFailed ? EnemyAIRetryBackoffSeconds : 0.0f));
			}
			return;
		}
		if (bDestinationFailed)
		{
			RecordFailedDestination(FinishedDestination);
		}
		else if (Result == ERTSSquadOrderResult::Arrived || Result == ERTSSquadOrderResult::Replaced
			|| Result == ERTSSquadOrderResult::Cancelled || Result == ERTSSquadOrderResult::Stopped)
		{
			AI.TrackedOrderDestination = FVector::ZeroVector;
			AI.TrackedOrderIssuedTime = -10000.0f;
		}
		EmitEnemyAIEvent(GroupKey, AI.TargetKey, static_cast<float>(Displacement),
			FString::Printf(TEXT("[EnemyAI] t=%.2f order_done type=%s seq=%llu result=%s disp=%.0f backoff=%.1f"), Now,
				FinishedKind == 1 ? TEXT("Move") : TEXT("AttackMove"), static_cast<unsigned long long>(FinishedSeq), SquadOrderResultName(Result), Displacement, bDestinationFailed ? EnemyAIRetryBackoffSeconds : 0.0f));
		// Let the completed order settle for one decision interval before issuing the next move.
		AI.NextOrderAllowedTime = FMath::Max(AI.NextOrderAllowedTime, Now + (bDestinationFailed ? EnemyAIRetryBackoffSeconds : 0.75f));
		return;
	}

	bHasActive = Movement->GetActiveOrder(GroupKey, ActiveOrder);
	bOwnOrderActive = bHasActive && AI.TrackedOrderSequence != 0 && ActiveOrder.Sequence == AI.TrackedOrderSequence;

	FVector Centroid = FVector::ZeroVector;
	int32 AliveCount = 0;
	ComputeCentroid(Centroid, AliveCount);
	bool bTargetDropped = false;
	if (AI.bHasTargetMemory)
	{
		const int32 TargetIdx = FindUnitIndexByKey(AI.TargetKey);
		if (!Units.IsValidIndex(TargetIdx) || !Units[TargetIdx].bAlive || Units[TargetIdx].Faction == ERTSCombatFaction::Enemy)
		{
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f target_drop target=%s reason=dead cooldown=%.2f"), Now, *AI.TargetKey.ToString(), EnemyAITargetCooldownSeconds));
			AI.bHasTargetMemory = false;
			AI.TargetKey = NAME_None;
			AI.TargetMemoryUntil = -1.0f;
			AI.TargetCooldownUntil = Now + EnemyAITargetCooldownSeconds;
			bTargetDropped = true;
		}
		else
		{
			const FUnit& TargetUnit = Units[TargetIdx];
			if (IsHostileVisibleToSquad(TargetIdx))
			{
				AI.TargetLocation = TargetUnit.Actor.IsValid() ? TargetUnit.Actor->GetActorLocation() : TargetUnit.LastLocation;
				AI.TargetLastSeenTime = Now;
				AI.TargetMemoryUntil = Now + EnemyAITargetMemorySeconds;
			}
			else if (Now > AI.TargetMemoryUntil)
			{
				EmitEnemyAIEvent(GroupKey, AI.TargetKey, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f target_drop target=%s reason=memory_expired cooldown=%.2f"), Now, *AI.TargetKey.ToString(), EnemyAITargetCooldownSeconds));
				AI.bHasTargetMemory = false;
				AI.TargetKey = NAME_None;
				AI.TargetMemoryUntil = -1.0f;
				AI.TargetCooldownUntil = Now + EnemyAITargetCooldownSeconds;
				bTargetDropped = true;
			}
		}
	}
	if (!AI.bHasTargetMemory && bAllowAcquire && Now >= AI.TargetCooldownUntil && AliveCount > 0)
	{
		int32 BestIdx = INDEX_NONE;
		double BestDistSq = TNumericLimits<double>::Max();
		for (int32 Index = 0; Index < Units.Num(); ++Index)
		{
			const FUnit& Unit = Units[Index];
			if (!Unit.bAlive || Unit.Faction != ERTSCombatFaction::Friendly)
			{
				continue;
			}
			if (!IsHostileVisibleToSquad(Index))
			{
				continue;
			}
			const FVector Loc = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
			const double DistSq = FVector::DistSquared2D(Centroid, Loc);
			if (DistSq < BestDistSq)
			{
				BestDistSq = DistSq;
				BestIdx = Index;
			}
		}
		if (BestIdx != INDEX_NONE)
		{
			const FUnit& Target = Units[BestIdx];
			AI.bHasTargetMemory = true;
			AI.TargetKey = Target.UnitKey;
			AI.TargetLocation = Target.Actor.IsValid() ? Target.Actor->GetActorLocation() : Target.LastLocation;
			AI.TargetLastSeenTime = Now;
			AI.TargetMemoryUntil = Now + EnemyAITargetMemorySeconds;
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, static_cast<float>(FMath::Sqrt(BestDistSq)),
				FString::Printf(TEXT("[EnemyAI] t=%.2f target_acquire target=%s dist=%.0f ttl=%.1f"), Now, *AI.TargetKey.ToString(), FMath::Sqrt(BestDistSq), EnemyAITargetMemorySeconds));
		}
	}

	const int32 Occupied = CountCoverOccupiedForGroup(GroupKey);
	const FName AssignedSegment = GroupCoverSegment.FindRef(GroupKey);
	const bool bCoverAssigned = !AssignedSegment.IsNone();
	if (Occupied > 0 && Occupied != AI.LastLoggedCoverOccupied)
	{
		EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(Occupied),
			FString::Printf(TEXT("[EnemyAI] t=%.2f cover_occupied occupied=%d seg=%s"), Now, Occupied, *AssignedSegment.ToString()));
	}
	if (bCoverAssigned || AI.bCoverOccupying)
	{
		if (bCoverAssigned)
		{
			AI.bCoverOccupying = true;
			const bool bPressureCleared = Squad->Suppression <= Tuning.SuppressionClearThreshold
				&& (Now - Squad->LastIncomingTime) >= EnemyAICoverReleaseSeconds;
			const bool bHoldElapsed = AI.CoverHoldUntil >= 0.0f && Now >= AI.CoverHoldUntil;
			if (!bPressureCleared && !bHoldElapsed)
			{
				AI.LastLoggedCoverOccupied = Occupied;
				return;
			}
			ReleaseGroupCover(GroupKey, TEXT("enemy AI pressure cleared"));
			AI.bCoverOccupying = false;
			AI.CoverHoldUntil = -1.0f;
			AI.LastLoggedCoverOccupied = 0;
			AI.CoverCooldownUntil = Now + EnemyAICoverCooldownSeconds;
			AI.NextOrderAllowedTime = Now + 0.35f;
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, Squad->Suppression,
				FString::Printf(TEXT("[EnemyAI] t=%.2f cover_release reason=%s suppression=%.1f"), Now,
					bPressureCleared ? TEXT("pressure_cleared") : TEXT("hold_elapsed"), Squad->Suppression));
		}
		else
		{
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, static_cast<float>(Occupied),
				FString::Printf(TEXT("[EnemyAI] t=%.2f cover_end occupied=%d reason=released_or_lost"), Now, Occupied));
			AI.bCoverOccupying = false;
			AI.CoverHoldUntil = -1.0f;
			AI.LastLoggedCoverOccupied = 0;
			AI.CoverCooldownUntil = FMath::Max(AI.CoverCooldownUntil, Now + EnemyAICoverCooldownSeconds);
		}
	}
	AI.LastLoggedCoverOccupied = Occupied;

	if (bOwnOrderActive)
	{
		if (!(bTargetDropped && AI.TrackedOrderKind == 2 && Now >= AI.NextOrderAllowedTime))
		{
			return;
		}
	}
	if (bHasActive && !bOwnOrderActive)
	{
		// Another controller (for example a validation probe) owns this squad's order; never fight it.
		return;
	}
	if (AI.bCoverApproach)
	{
		return;
	}

	auto IssueEnemyOrder = [&](bool bMoveOrder, const FVector& Destination, const FString& Reason, float Value) -> bool
	{
		FRTSSquadOrder Order;
		Order.Type = bMoveOrder ? ERTSSquadOrderType::Move : ERTSSquadOrderType::AttackMove;
		Order.Source = ERTSSquadOrderSource::AI;
		Order.Destination = Destination;
		// Loose formation keeps the AI's own orders off the Compact-only exit-lane merge path.
		Order.Formation = ERTSFormation::Loose;
		Order.Speed = bMoveOrder ? 600.0f : 520.0f;
		Order.TimeoutSeconds = bMoveOrder ? 9.0f : 12.0f;
		Order.bInterruptible = true;
		Order.bQueue = false;
		const FRTSSquadFeedback Fb = Movement->SubmitOrder(GroupKey, Order);
		if (Fb.Result == ERTSSquadOrderResult::Accepted)
		{
			AI.TrackedOrderSequence = Fb.Sequence;
			AI.TrackedOrderKind = bMoveOrder ? 1 : 2;
			AI.TrackedOrderDestination = Destination;
			AI.TrackedOrderStartCentroid = Centroid;
			AI.TrackedOrderIssuedTime = Now;
			AI.NextOrderAllowedTime = Now + EnemyAIOrderCooldown;
			++AI.OrderCounter;
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, Value,
				FString::Printf(TEXT("[EnemyAI] t=%.2f order=%s result=Accepted seq=%llu dest=(%.0f,%.0f,%.0f) reason=%s"), Now,
					bMoveOrder ? TEXT("Move") : TEXT("AttackMove"), static_cast<unsigned long long>(Fb.Sequence), Destination.X, Destination.Y, Destination.Z, *Reason));
			return true;
		}
		const bool bDestinationFailure = IsDestinationFailure(Fb.Result);
		if (bDestinationFailure)
		{
			RecordFailedDestination(Destination);
		}
		else
		{
			AI.NextOrderAllowedTime = Now + 0.9f;
		}
		EmitEnemyAIEvent(GroupKey, AI.TargetKey, static_cast<float>(int32(Fb.Result)),
			FString::Printf(TEXT("[EnemyAI] t=%.2f order=%s result=%s dest=(%.0f,%.0f,%.0f) reason=%s backoff=%.1f"), Now,
				bMoveOrder ? TEXT("Move") : TEXT("AttackMove"), SquadOrderResultName(Fb.Result), Destination.X, Destination.Y, Destination.Z, *Reason, bDestinationFailure ? EnemyAIRetryBackoffSeconds : 0.0f));
		return false;
	};

	if (Now < AI.NextOrderAllowedTime)
	{
		return;
	}
	const bool bPressure = Squad->Suppression >= EnemyAICoverPressureSuppression
		|| (Now - Squad->LastIncomingTime) <= EnemyAICoverIncomingSeconds;
	TArray<FVector> HostileLocations;
	for (int32 HostileIndex = 0; HostileIndex < Units.Num(); ++HostileIndex)
	{
		const FUnit& Hostile = Units[HostileIndex];
		if (!Hostile.bAlive || Hostile.Faction != ERTSCombatFaction::Friendly)
		{
			continue;
		}
		if (IsHostileVisibleToSquad(HostileIndex))
		{
			HostileLocations.Add(Hostile.Actor.IsValid() ? Hostile.Actor->GetActorLocation() : Hostile.LastLocation);
		}
	}
	if (AI.bHasTargetMemory && Now <= AI.TargetMemoryUntil)
	{
		const bool bAlreadyListed = HostileLocations.ContainsByPredicate([&AI](const FVector& Existing)
		{
			return FVector::DistSquared2D(Existing, AI.TargetLocation) < 1.0;
		});
		if (!bAlreadyListed)
		{
			HostileLocations.Add(AI.TargetLocation);
		}
	}
	TArray<FVector> MoveAvoidLocations = HostileLocations;
	if (HasRecentFailedDestination())
	{
		MoveAvoidLocations.Add(AI.TrackedOrderDestination);
	}

	if (!HostileLocations.IsEmpty() && bPressure && Now >= AI.CoverCooldownUntil)
	{
		int32 BestSegment = INDEX_NONE;
		int32 BestScore = TNumericLimits<int32>::Max();
		FVector BestApproach = FVector::ZeroVector;
		TArray<FVector> OwnLocations;
		for (const FUnit& Unit : Units)
		{
			if (Unit.bAlive && Unit.GroupKey == GroupKey)
			{
				OwnLocations.Add(Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation);
			}
		}
		for (int32 SegmentIndex = 0; SegmentIndex < CoverSystem.NumSegments(); ++SegmentIndex)
		{
			if (!CoverSystem.IsSegmentOperational(SegmentIndex) || CoverSystem.IsSegmentReservedByOtherGroup(SegmentIndex, GroupKey)
				|| CoverSystem.NumFreeSlots(SegmentIndex, GroupKey) <= 0)
			{
				continue;
			}
			const FRTSCoverSegment* Segment = CoverSystem.GetSegment(SegmentIndex);
			if (!Segment)
			{
				continue;
			}
			bool bTooCloseToHostile = false;
			for (const FRTSCoverSlot& Slot : Segment->Slots)
			{
				for (const FVector& Hostile : HostileLocations)
				{
					if (FVector::Dist2D(Slot.Location, Hostile) < EnemyAICoverSafetyRadius)
					{
						bTooCloseToHostile = true;
						break;
					}
				}
				if (bTooCloseToHostile)
				{
					break;
				}
			}
			if (bTooCloseToHostile)
			{
				continue;
			}
			// Authored slots can be pinched between neighboring props; require a clear and reachable slot.
			bool bHasUsableSlot = false;
			for (int32 SlotIndex = 0; SlotIndex < Segment->Slots.Num(); ++SlotIndex)
			{
				const FRTSCoverSlot& Slot = Segment->Slots[SlotIndex];
				if (Slot.bReserved && Slot.GroupKey != GroupKey)
				{
					continue;
				}
				FVector SlotFeet = FVector::ZeroVector;
				if (!FRTSFormationPlanner::ProjectGround(*World, Slot.Location, 160.0, SlotFeet)
					|| !FRTSFormationPlanner::IsClear(*World, SlotFeet))
				{
					continue;
				}
				TArray<FVector> SlotPath;
				if (FRTSFormationPlanner::FindPath(*World, Centroid, SlotFeet, SlotPath) && !SlotPath.IsEmpty())
				{
					bHasUsableSlot = true;
					break;
				}
			}
			if (!bHasUsableSlot)
			{
				continue;
			}
			const int32 Score = CoverSystem.ScoreSegment(SegmentIndex, GroupKey, OwnLocations, HostileLocations);
			if (Score < 0)
			{
				continue;
			}
			const FVector Anchor = Segment->Center + Segment->ProtectNormal * Segment->SlotOffset;
			const FVector Desired = Anchor + Segment->ProtectNormal * EnemyAICoverApproachOffset;
			FVector Approach = FVector::ZeroVector;
			if (!FindEnemyMoveDestination(Desired, Centroid, AliveCount, MoveAvoidLocations, EnemyAICoverSafetyRadius, Approach))
			{
				continue;
			}
			if (Score < BestScore)
			{
				BestScore = Score;
				BestSegment = SegmentIndex;
				BestApproach = Approach;
			}
		}
		if (BestSegment != INDEX_NONE)
		{
			const FRTSCoverSegment* Segment = CoverSystem.GetSegment(BestSegment);
			const FName SegmentId = Segment ? Segment->SegmentId : NAME_None;
			const float SuppressionBefore = Squad->Suppression;
			if (IssueEnemyOrder(true, BestApproach, bPressure ? TEXT("cover_pressure") : TEXT("cover_idle"), SuppressionBefore))
			{
				AI.bCoverApproach = true;
				AI.CoverApproachSegment = SegmentId;
				AI.CoverApproachDestination = BestApproach;
				AI.CoverApproachStartTime = Now;
				return;
			}
			AI.CoverCooldownUntil = Now + 2.0f;
		}
	}

	if (!AI.bHasTargetMemory || bTargetDropped)
	{
		// Lost contact: patrol fixed scene points that never depend on friendly positions.
		const FVector PatrolPoints[] =
		{
			FVector(-1700.0, 600.0, 0.0),
			FVector(-200.0, 700.0, 0.0),
			FVector(300.0, -1900.0, 0.0),
			FVector(-2300.0, -300.0, 0.0),
			FVector(100.0, 200.0, 0.0),
			FVector(-2700.0, 400.0, 0.0)
		};
		const int32 PatrolCount = UE_ARRAY_COUNT(PatrolPoints);
		const int32 PatrolStart = FMath::Abs(AI.OrderCounter) % PatrolCount;
		TArray<FVector> PatrolAvoidLocations;
		if (HasRecentFailedDestination())
		{
			PatrolAvoidLocations.Add(AI.TrackedOrderDestination);
		}
		FVector PatrolDestination = FVector::ZeroVector;
		int32 ChosenPatrol = INDEX_NONE;
		for (int32 Attempt = 0; Attempt < PatrolCount; ++Attempt)
		{
			const int32 PatrolIndex = (PatrolStart + Attempt) % PatrolCount;
			const FVector DesiredPatrol = PatrolPoints[PatrolIndex];
			if (HasRecentFailedDestination() && FVector::Dist2D(DesiredPatrol, AI.TrackedOrderDestination) < EnemyAIFailedDestinationRadius)
			{
				continue;
			}
			FVector Candidate = FVector::ZeroVector;
			if (!FindEnemyMoveDestination(DesiredPatrol, Centroid, AliveCount, PatrolAvoidLocations, 400.0f, Candidate))
			{
				continue;
			}
			if (HasRecentFailedDestination() && FVector::Dist2D(Candidate, AI.TrackedOrderDestination) < EnemyAIFailedDestinationRadius)
			{
				continue;
			}
			PatrolDestination = Candidate;
			ChosenPatrol = PatrolIndex;
			break;
		}
		if (ChosenPatrol == INDEX_NONE)
		{
			AI.NextOrderAllowedTime = Now + 0.9f;
			EmitEnemyAIEvent(GroupKey, NAME_None, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f order=AttackMove result=NoDestination reason=patrol_search_failed"), Now));
			return;
		}
		IssueEnemyOrder(false, PatrolDestination, FString::Printf(TEXT("advance_search_patrol%d"), ChosenPatrol), 0.0f);
		return;
	}
	FVector TargetLoc = AI.TargetLocation;
	FVector ToTarget = TargetLoc - Centroid;
	ToTarget.Z = 0.0;
	const double DistToTarget = ToTarget.Size();
	FVector DesiredDest = TargetLoc;
	if (DistToTarget > EnemyAITacticalRadius + 250.0)
	{
		const FVector Dir = ToTarget.GetSafeNormal2D();
		DesiredDest = TargetLoc - Dir * EnemyAITacticalRadius;
	}
	else if (DistToTarget < EnemyAITacticalRadius - 250.0)
	{
		FVector Dir = Centroid - TargetLoc;
		Dir.Z = 0.0;
		Dir = Dir.GetSafeNormal2D();
		if (Dir.IsNearlyZero())
		{
			Dir = FVector::ForwardVector;
		}
		DesiredDest = TargetLoc + Dir * EnemyAITacticalRadius;
	}
	else
	{
		FVector Radial = Centroid - TargetLoc;
		Radial.Z = 0.0;
		Radial = Radial.GetSafeNormal2D();
		if (Radial.IsNearlyZero())
		{
			Radial = FVector::ForwardVector;
		}
		const float Angle = (AI.OrderCounter % 2 == 0 ? 1.0f : -1.0f) * FMath::DegreesToRadians(70.0f);
		const double CosA = FMath::Cos(Angle);
		const double SinA = FMath::Sin(Angle);
		const FVector Rotated(Radial.X * CosA - Radial.Y * SinA, Radial.X * SinA + Radial.Y * CosA, 0.0);
		DesiredDest = TargetLoc + Rotated * EnemyAITacticalRadius;
	}
	FVector Destination = FVector::ZeroVector;
	if (!FindEnemyMoveDestination(DesiredDest, Centroid, AliveCount, MoveAvoidLocations, 400.0f, Destination)
		|| (HasRecentFailedDestination() && FVector::Dist2D(Destination, AI.TrackedOrderDestination) < EnemyAIFailedDestinationRadius))
	{
		AI.NextOrderAllowedTime = Now + 0.9f;
		EmitEnemyAIEvent(GroupKey, AI.TargetKey, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f order=AttackMove result=NoDestination desired=(%.0f,%.0f) reason=search_failed"), Now, DesiredDest.X, DesiredDest.Y));
		return;
	}
	const FString Reason = AI.bHasTargetMemory ? TEXT("engage_maneuver") : TEXT("advance_search");
	IssueEnemyOrder(false, Destination, Reason, static_cast<float>(DistToTarget));
}

void URTSCombatSimulation::Tick(float DeltaTime)
{
	UWorld* World = GetWorld();
	if (!World || !bScenarioStarted || World->IsPaused() || Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}
	const float Dt = FMath::Clamp(DeltaTime, 0.0f, 0.25f);
	ElapsedSeconds += Dt;

	PruneInvalidUnits();
	if (Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}

	if (bBufferActive)
	{
		BufferRemaining = FMath::Max(0.0f, BufferRemaining - Dt);
		if (BufferRemaining <= 0.0f)
		{
			bBufferActive = false;
			EmitEvent(ERTSCombatEventType::BufferEnd, NAME_None, NAME_None, 0.0f, TEXT("Entry buffer ended; weapons live"));
		}
	}

	for (FUnit& Unit : Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		Unit.FireCooldown = FMath::Max(0.0f, Unit.FireCooldown - Dt);
		if (Unit.Energy < Unit.MaxEnergy)
		{
			Unit.Energy = FMath::Min(Unit.MaxEnergy, Unit.Energy + EnergyRegenPerSecond * Dt);
			Unit.MinEnergySeen = FMath::Min(Unit.MinEnergySeen, Unit.Energy);
		}
		if (Unit.bRecharging && Unit.Energy >= EnergyCostPerPulse)
		{
			Unit.bRecharging = false;
			++Unit.RechargeCycles;
			++RechargeRecoveries;
			EmitEvent(ERTSCombatEventType::EnergyRecovered, Unit.UnitKey, NAME_None, Unit.Energy,
				TEXT("Energy replenished to pulse cost"));
		}
	}

	UpdateSquadStates(Dt);
	UpdateCoverStates(Dt);
	const bool bAllowAcquire = !bBufferActive;
	RefreshOcclusionAndTargets(bAllowAcquire);
	UpdateEnemyAI(Dt, bAllowAcquire);
	if (!bAllowAcquire || Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}

	for (int32 Index = 0; Index < Units.Num() && Outcome == ERTSCombatOutcome::Ongoing; ++Index)
	{
		FUnit& Unit = Units[Index];
		if (!Unit.bAlive || IsSquadRetreating(Unit.GroupKey) || !Units.IsValidIndex(Unit.TargetIndex) || !Units[Unit.TargetIndex].bAlive)
		{
			continue;
		}
		if (Unit.FireCooldown <= 0.0f && Unit.Energy >= EnergyCostPerPulse)
		{
			FirePulse(Index, Unit.TargetIndex);
		}
	}
}

FRTSCombatSnapshot URTSCombatSimulation::GetSnapshot() const
{
	FRTSCombatSnapshot Snapshot;
	Snapshot.Outcome = Outcome;
	const UWorld* World = GetWorld();
	Snapshot.bPaused = World ? World->IsPaused() : false;
	Snapshot.bBufferActive = bBufferActive;
	Snapshot.BufferRemaining = BufferRemaining;
	Snapshot.BufferDuration = BufferDuration;
	Snapshot.ElapsedSeconds = ElapsedSeconds;
	Snapshot.TotalShotsFired = TotalShotsFired;
	Snapshot.TotalDamageApplied = TotalDamageApplied;
	Snapshot.MinEnergyObserved = MinEnergyObserved;
	Snapshot.RechargeStarts = RechargeStarts;
	Snapshot.RechargeRecoveries = RechargeRecoveries;
	Snapshot.OccludedEnemyPairs = OccludedEnemyPairs;
	Snapshot.ActiveEngagements = 0;
	Snapshot.RetreatingSquads = 0;
	Snapshot.TotalRetreats = TotalRetreats;
	Snapshot.RetreatFailures = TotalRetreatFailures;
	Snapshot.RetreatRecoveries = TotalRetreatRecoveries;
	Snapshot.CoverMitigatedHits = CoverMitigatedHits;
	Snapshot.CoverMitigatedDamage = CoverMitigatedDamage;
	Snapshot.CoverReservations = CoverReservations;
	Snapshot.CoverReleases = CoverReleases;
	Snapshot.CoverInvalidations = CoverInvalidations;
	for (int32 SegmentIndex = 0; SegmentIndex < CoverSystem.NumSegments(); ++SegmentIndex)
	{
		Snapshot.CoverReservedSlots += CoverSystem.NumReservedSlots(SegmentIndex);
	}
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Unit = Units[Index];
		FRTSCombatUnitSnapshot Entry;
		Entry.UnitKey = Unit.UnitKey;
		Entry.GroupKey = Unit.GroupKey;
		Entry.Faction = Unit.Faction;
		Entry.bAlive = Unit.bAlive;
		Entry.Health = Unit.Health;
		Entry.MaxHealth = Unit.MaxHealth;
		Entry.Energy = Unit.Energy;
		Entry.MaxEnergy = Unit.MaxEnergy;
		Entry.EnergyCost = EnergyCostPerPulse;
		Entry.FireInterval = FireIntervalSeconds * GetSquadFireIntervalScale(Unit.GroupKey);
		Entry.FireCooldown = Unit.FireCooldown;
		Entry.bRecharging = Unit.bRecharging;
		if (const FSquadState* Squad = FindSquad(Unit.GroupKey))
		{
			Entry.SquadSuppression = Squad->Suppression;
			Entry.SquadMorale = Squad->Morale;
		}
		const bool bTargetValid = Unit.bAlive && !IsSquadRetreating(Unit.GroupKey) && Units.IsValidIndex(Unit.TargetIndex)
			&& Units[Unit.TargetIndex].bAlive
			&& Units[Unit.TargetIndex].Faction != Unit.Faction
			&& FVector::Dist(Unit.LastLocation, Units[Unit.TargetIndex].LastLocation) <= CombatRange
			&& HasLineOfSightBetween(Index, Unit.TargetIndex);
		Entry.bHasTarget = bTargetValid;
		if (Entry.bHasTarget)
		{
			Entry.TargetKey = Units[Unit.TargetIndex].UnitKey;
			Entry.DistanceToTarget = static_cast<float>(FVector::Dist(Unit.LastLocation, Units[Unit.TargetIndex].LastLocation));
			++Snapshot.ActiveEngagements;
		}
		Entry.bTargetOccluded = Unit.bTargetOccluded;
		Entry.Location = Unit.LastLocation;
		Entry.ShotsFired = Unit.ShotsFired;
		Entry.MinEnergySeen = Unit.MinEnergySeen;
		Entry.RechargeCycles = Unit.RechargeCycles;
		Entry.CoverSegmentId = Unit.CoverSegmentId;
		Entry.CoverSlotIndex = Unit.CoverSlotIndex;
		Entry.bHasCoverSlot = Unit.CoverSlotIndex != INDEX_NONE;
		Entry.bCoverMoving = Unit.bCoverMoving;
		Entry.bInCover = IsUnitInCoverNow(Unit);
		Entry.CoverSlotLocation = Unit.CoverSlotLocation;
		Entry.CoverLastIncomingDamageScale = Unit.CoverLastIncomingDamageScale;
		Entry.CoverLastIncomingSuppressionScale = Unit.CoverLastIncomingSuppressionScale;
		Entry.CoverProtectedHits = Unit.CoverProtectedHits;
		const int32 CoverSegmentIndex = CoverSystem.FindSegmentIndex(Unit.CoverSegmentId);
		if (const FRTSCoverSegment* CoverSegment = CoverSystem.GetSegment(CoverSegmentIndex))
		{
			Entry.CoverDamageScale = Entry.bInCover ? CoverSegment->DamageScale : 1.0f;
			Entry.CoverSuppressionScale = Entry.bInCover ? CoverSegment->SuppressionScale : 1.0f;
			if (Entry.bInCover)
			{
				const int32 EnemyIndex = FindNearestAliveEnemyIndex(Index);
				if (Units.IsValidIndex(EnemyIndex))
				{
					const FVector EnemyLocation = Units[EnemyIndex].Actor.IsValid() ? Units[EnemyIndex].Actor->GetActorLocation() : Units[EnemyIndex].LastLocation;
					Entry.bCoverDirectionProtected = CoverSystem.IsDirectionProtected(CoverSegmentIndex, Unit.LastLocation, EnemyLocation);
				}
			}
		}
		if (Entry.bInCover)
		{
			++Snapshot.CoverOccupiedSlots;
		}
		Snapshot.Units.Add(MoveTemp(Entry));
		if (Unit.Faction == ERTSCombatFaction::Friendly)
		{
			++Snapshot.FriendlyTotal;
			if (Unit.bAlive) { ++Snapshot.FriendlyAlive; }
		}
		else
		{
			++Snapshot.EnemyTotal;
			if (Unit.bAlive) { ++Snapshot.EnemyAlive; }
		}
	}
	TArray<FName> SquadKeys;
	Squads.GenerateKeyArray(SquadKeys);
	SquadKeys.Sort(FNameLexicalLess());
	for (FName Key : SquadKeys)
	{
		const FSquadState& Squad = Squads.FindChecked(Key);
		FRTSCombatSquadSnapshot Entry;
		Entry.GroupKey = Key;
		Entry.Faction = Squad.Faction;
		for (const FUnit& Unit : Units)
		{
			if (Unit.GroupKey == Key)
			{
				++Entry.TotalCount;
				if (Unit.bAlive) { ++Entry.AliveCount; }
			}
		}
		const float Norm = FMath::Clamp(Squad.Suppression / FMath::Max(1.0f, Tuning.MaxSuppression), 0.0f, 1.0f);
		Entry.Suppression = Squad.Suppression;
		Entry.Morale = Squad.Morale;
		Entry.EffectiveSpeedScale = Squad.Faction == ERTSCombatFaction::Friendly ? FMath::Lerp(1.0f, FMath::Clamp(Tuning.MinSpeedScale, 0.05f, 1.0f), Norm) : 1.0f;
		Entry.EffectiveFireIntervalScale = FMath::Lerp(1.0f, FMath::Max(1.0f, Tuning.MaxFireIntervalScale), Norm);
		Entry.bSuppressed = Squad.Suppression >= Tuning.SuppressionHighThreshold;
		Entry.bMoraleBroken = Squad.Morale <= Tuning.RetreatMoraleThreshold;
		Entry.bRetreating = Squad.bRetreating;
		Entry.RetreatPhase = Squad.RetreatPhase;
		Entry.bAutoRetreatArmed = Squad.bAutoRetreatArmed;
		Entry.RetreatCooldown = Squad.RetreatCooldown;
		Entry.SafeSeconds = Squad.SafeSeconds;
		Entry.RallyPoint = Squad.RallyPoint;
		Entry.RetreatAttempts = Squad.RetreatAttempts;
		Entry.RetreatFailures = Squad.RetreatFailures;
		Entry.TimeSinceIncomingFire = FMath::Clamp(ElapsedSeconds - Squad.LastIncomingTime, 0.0f, 1000.0f);
		Entry.CoverSegmentId = GroupCoverSegment.FindRef(Key);
		Entry.CoverReservedSlots = CoverSystem.CountGroupReserved(Key);
		Entry.bCoverReserved = Entry.CoverReservedSlots > 0;
		Entry.CoverOccupiedSlots = CountCoverOccupiedForGroup(Key);
		Entry.CoverAnchorLocation = GetCoverAnchorOfGroup(Key);
		if (Entry.bRetreating) { ++Snapshot.RetreatingSquads; }
		Snapshot.Squads.Add(MoveTemp(Entry));
	}
	return Snapshot;
}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
static void RunCombatRetreatCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation)
	{
		return;
	}
	int32 Accepted = 0;
	if (Args.Num() > 0)
	{
		Accepted = Simulation->ManualRetreat(FName(*Args[0])) ? 1 : 0;
	}
	else
	{
		Accepted = Simulation->ManualRetreatAll();
	}
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombat] manual retreat requested groups=%d accepted=%d"), Args.Num() > 0 ? 1 : 2, Accepted), true, true, FLinearColor(1.0f, 0.72f, 0.32f), 3.0f, FName(TEXT("RTSCombatRetreat")));
}
static FAutoConsoleCommandWithWorldAndArgs GCombatRetreatCommand(
	TEXT("RTSCombatRetreat"),
	TEXT("Manual retreat for friendly squads: RTSCombatRetreat [GroupKey]"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatRetreatCommand));

static const FRTSCombatSquadSnapshot* FindSquadSnapshot(const FRTSCombatSnapshot& Snapshot, FName GroupKey)
{
	for (const FRTSCombatSquadSnapshot& Entry : Snapshot.Squads)
	{
		if (Entry.GroupKey == GroupKey)
		{
			return &Entry;
		}
	}
	return nullptr;
}

static const FRTSCombatUnitSnapshot* FindUnitSnapshot(const FRTSCombatSnapshot& Snapshot, FName UnitKey)
{
	for (const FRTSCombatUnitSnapshot& Entry : Snapshot.Units)
	{
		if (Entry.UnitKey == UnitKey)
		{
			return &Entry;
		}
	}
	return nullptr;
}

static void RunCombatCoverCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation)
	{
		return;
	}
	if (Args.Num() > 0)
	{
		const FName GroupKey(*Args[0]);
		const FName Preferred = Args.Num() > 1 ? FName(*Args[1]) : NAME_None;
		const bool bAccepted = Simulation->TakeCover(GroupKey, Preferred);
		const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
		const FRTSCombatSquadSnapshot* Squad = FindSquadSnapshot(Snapshot, GroupKey);
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] group=%s requested=%s accepted=%d reservedSlots=%d occupied=%d anchor=(%.0f,%.0f,%.0f)"),
			*GroupKey.ToString(), Preferred.IsNone() ? TEXT("auto") : *Preferred.ToString(), bAccepted ? 1 : 0,
			Squad ? Squad->CoverReservedSlots : 0, Squad ? Squad->CoverOccupiedSlots : 0,
			Squad ? Squad->CoverAnchorLocation.X : 0.0f, Squad ? Squad->CoverAnchorLocation.Y : 0.0f, Squad ? Squad->CoverAnchorLocation.Z : 0.0f),
			true, true, FLinearColor(0.35f, 1.0f, 0.75f), 4.0f, FName(TEXT("RTSCombatCover")));
	}
	else
	{
		const int32 Accepted = Simulation->TakeCoverAll();
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] all groups accepted=%d"), Accepted),
			true, true, FLinearColor(0.35f, 1.0f, 0.75f), 4.0f, FName(TEXT("RTSCombatCover")));
	}
}
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverCommand(
	TEXT("RTSCombatCover"),
	TEXT("Cover entry: RTSCombatCover [GroupKey] [SegmentId] (no args = all friendly squads)"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverCommand));

static void RunCombatCoverReleaseCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation || Args.Num() < 1)
	{
		return;
	}
	const FName GroupKey(*Args[0]);
	const bool bReleased = Simulation->ReleaseCover(GroupKey);
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] release group=%s released=%d"), *GroupKey.ToString(), bReleased ? 1 : 0),
		true, true, FLinearColor(1.0f, 0.72f, 0.32f), 4.0f, FName(TEXT("RTSCombatCover")));
}
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverReleaseCommand(
	TEXT("RTSCombatCoverRelease"),
	TEXT("Release cover reservation/occupancy: RTSCombatCoverRelease <GroupKey>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverReleaseCommand));

static void RunCombatCoverSetEnabled(const TArray<FString>& Args, UWorld* World, bool bEnabled)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation || Args.Num() < 1)
	{
		return;
	}
	const FName SegmentId(*Args[0]);
	const bool bOk = Simulation->SetCoverSegmentEnabled(SegmentId, bEnabled);
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] segment=%s enabled=%d ok=%d"), *SegmentId.ToString(), bEnabled ? 1 : 0, bOk ? 1 : 0),
		true, true, bEnabled ? FLinearColor(0.35f, 1.0f, 0.75f) : FLinearColor(1.0f, 0.35f, 0.25f), 4.0f, FName(TEXT("RTSCombatCover")));
}
static void RunCombatCoverInvalidateCommand(const TArray<FString>& Args, UWorld* World)
{
	RunCombatCoverSetEnabled(Args, World, false);
}
static void RunCombatCoverRestoreCommand(const TArray<FString>& Args, UWorld* World)
{
	RunCombatCoverSetEnabled(Args, World, true);
}
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverInvalidateCommand(
	TEXT("RTSCombatCoverInvalidate"),
	TEXT("Invalidate a cover segment and release its reservations: RTSCombatCoverInvalidate <SegmentId>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverInvalidateCommand));
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverRestoreCommand(
	TEXT("RTSCombatCoverRestore"),
	TEXT("Re-enable a cover segment: RTSCombatCoverRestore <SegmentId>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverRestoreCommand));

static void RunCombatCoverStatusCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation)
	{
		return;
	}
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCoverStatus] reservedSlots=%d occupiedSlots=%d mitigatedHits=%d mitigatedDamage=%.1f reservations=%d releases=%d invalidations=%d"),
		Snapshot.CoverReservedSlots, Snapshot.CoverOccupiedSlots, Snapshot.CoverMitigatedHits, Snapshot.CoverMitigatedDamage,
		Snapshot.CoverReservations, Snapshot.CoverReleases, Snapshot.CoverInvalidations),
		true, true, FLinearColor(0.45f, 0.95f, 1.0f), 4.0f, FName(TEXT("RTSCoverStatus")));
	for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
	{
		if (Squad.bCoverReserved || Squad.CoverOccupiedSlots > 0)
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCoverStatus] squad=%s seg=%s reserved=%d occupied=%d anchor=(%.0f,%.0f,%.0f)"),
				*Squad.GroupKey.ToString(), *Squad.CoverSegmentId.ToString(), Squad.CoverReservedSlots, Squad.CoverOccupiedSlots,
				Squad.CoverAnchorLocation.X, Squad.CoverAnchorLocation.Y, Squad.CoverAnchorLocation.Z),
				true, true, FLinearColor(0.45f, 0.95f, 1.0f), 4.0f, FName(TEXT("RTSCoverStatus")));
		}
	}
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (!Unit.bHasCoverSlot && !Unit.bInCover)
		{
			continue;
		}
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCoverStatus] unit=%s group=%s seg=%s slot=%d moving=%d inCover=%d dirProtected=%d pos=(%.0f,%.0f) slotPos=(%.0f,%.0f) scales=%.2f/%.2f last=%.2f/%.2f hits=%d"),
			*Unit.UnitKey.ToString(), *Unit.GroupKey.ToString(), *Unit.CoverSegmentId.ToString(), Unit.CoverSlotIndex,
			Unit.bCoverMoving ? 1 : 0, Unit.bInCover ? 1 : 0, Unit.bCoverDirectionProtected ? 1 : 0,
			Unit.Location.X, Unit.Location.Y, Unit.CoverSlotLocation.X, Unit.CoverSlotLocation.Y,
			Unit.CoverDamageScale, Unit.CoverSuppressionScale, Unit.CoverLastIncomingDamageScale, Unit.CoverLastIncomingSuppressionScale, Unit.CoverProtectedHits),
			true, true, FLinearColor(0.45f, 0.95f, 1.0f), 4.0f, FName(TEXT("RTSCoverStatus")));
	}
}
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverStatusCommand(
	TEXT("RTSCombatCoverStatus"),
	TEXT("Print cover snapshot state and coordinates"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverStatusCommand));

static void RunCombatCoverTestHitCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation || Args.Num() < 2)
	{
		return;
	}
	const FName TargetKey(*Args[0]);
	const FName SourceKey(*Args[1]);
	const float RawAmount = Args.Num() > 2 ? FCString::Atof(*Args[2]) : 20.0f;
	const FRTSCombatSnapshot Before = Simulation->GetSnapshot();
	const FRTSCombatUnitSnapshot* TargetBefore = FindUnitSnapshot(Before, TargetKey);
	const FRTSCombatSquadSnapshot* SquadBefore = TargetBefore ? FindSquadSnapshot(Before, TargetBefore->GroupKey) : nullptr;
	const float HealthBefore = TargetBefore ? TargetBefore->Health : 0.0f;
	const float SuppBefore = SquadBefore ? SquadBefore->Suppression : 0.0f;
	const float MoraleBefore = SquadBefore ? SquadBefore->Morale : 0.0f;
	const float Applied = Simulation->ApplyIncomingDamage(TargetKey, RawAmount, SourceKey, 1.0f, 1.0f);
	const FRTSCombatSnapshot After = Simulation->GetSnapshot();
	const FRTSCombatUnitSnapshot* TargetAfter = FindUnitSnapshot(After, TargetKey);
	const FRTSCombatSquadSnapshot* SquadAfter = TargetAfter ? FindSquadSnapshot(After, TargetAfter->GroupKey) : nullptr;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCoverTestHit] target=%s source=%s raw=%.0f applied=%.1f health=%.1f->%.1f lastCoverScales=%.2f/%.2f protectedHits=%d inCover=%d squadSupp=%.1f->%.1f squadMorale=%.1f->%.1f"),
		*TargetKey.ToString(), *SourceKey.ToString(), RawAmount, Applied, HealthBefore, TargetAfter ? TargetAfter->Health : 0.0f,
		TargetAfter ? TargetAfter->CoverLastIncomingDamageScale : 1.0f, TargetAfter ? TargetAfter->CoverLastIncomingSuppressionScale : 1.0f,
		TargetAfter ? TargetAfter->CoverProtectedHits : 0, (TargetAfter && TargetAfter->bInCover) ? 1 : 0,
		SuppBefore, SquadAfter ? SquadAfter->Suppression : 0.0f, MoraleBefore, SquadAfter ? SquadAfter->Morale : 0.0f),
		true, true, FLinearColor(1.0f, 0.86f, 0.4f), 5.0f, FName(TEXT("RTSCoverTestHit")));
}
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverTestHitCommand(
	TEXT("RTSCombatCoverTestHit"),
	TEXT("Apply a test hit via ApplyIncomingDamage: RTSCombatCoverTestHit <TargetUnitKey> <SourceKey> [RawAmount]"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverTestHitCommand));

static void RunCombatCoverMoveOutCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	if (!Simulation || !Movement || Args.Num() < 1)
	{
		return;
	}
	const FName GroupKey(*Args[0]);
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	FVector Centroid = FVector::ZeroVector;
	int32 Count = 0;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (Unit.GroupKey == GroupKey && Unit.bAlive)
		{
			Centroid += Unit.Location;
			++Count;
		}
	}
	if (Count <= 0)
	{
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] moveOut group=%s no alive units"), *GroupKey.ToString()), true, true, FLinearColor(1.0f, 0.35f, 0.25f), 4.0f, FName(TEXT("RTSCombatCover")));
		return;
	}
	Centroid /= Count;
	FVector Destination = FVector::ZeroVector;
	bool bFound = false;
	for (int32 Ring = 1; Ring <= 3 && !bFound; ++Ring)
	{
		for (int32 Step = 0; Step < 8; ++Step)
		{
			const double Angle = Step * UE_PI / 4.0;
			const FVector Candidate = Centroid + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (1600.0 * Ring);
			FVector Ground = FVector::ZeroVector;
			if (FRTSFormationPlanner::ProjectGround(*World, Candidate, 200.0, Ground)
				&& FRTSFormationPlanner::IsClear(*World, Ground)
				&& FMath::Abs(Ground.X) < 8500.0 && FMath::Abs(Ground.Y) < 7000.0)
			{
				Destination = Ground;
				bFound = true;
				break;
			}
		}
	}
	if (!bFound)
	{
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] moveOut group=%s no destination"), *GroupKey.ToString()), true, true, FLinearColor(1.0f, 0.35f, 0.25f), 4.0f, FName(TEXT("RTSCombatCover")));
		return;
	}
	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::Move;
	Order.Source = ERTSSquadOrderSource::Player;
	Order.Destination = Destination;
	Order.Formation = ERTSFormation::Compact;
	Order.Speed = 520.0f;
	Order.TimeoutSeconds = 25.0f;
	Order.bInterruptible = true;
	Order.bQueue = false;
	const FRTSSquadFeedback Feedback = Movement->SubmitOrder(GroupKey, Order);
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCombatCover] moveOut group=%s dest=(%.0f,%.0f,%.0f) result=%d seq=%llu"),
		*GroupKey.ToString(), Destination.X, Destination.Y, Destination.Z, int32(Feedback.Result), static_cast<unsigned long long>(Feedback.Sequence)),
		true, true, FLinearColor(1.0f, 0.78f, 0.35f), 4.0f, FName(TEXT("RTSCombatCover")));
}
static FAutoConsoleCommandWithWorldAndArgs GCombatCoverMoveOutCommand(
	TEXT("RTSCombatCoverMoveOut"),
	TEXT("Submit a real squad move order away from cover: RTSCombatCoverMoveOut <GroupKey>"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunCombatCoverMoveOutCommand));
#endif
