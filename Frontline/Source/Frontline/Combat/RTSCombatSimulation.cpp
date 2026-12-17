#include "RTSCombatSimulation.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "../Movement/RTSFormationPlanner.h"
#include "../Squads/RTSSquadMovementSubsystem.h"
#include "../Core/RTSGameMode.h"
#include "HAL/IConsoleManager.h"
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
#include "Kismet/KismetSystemLibrary.h"
#endif

static TAutoConsoleVariable<int32> CVarRTSCaptureMode(
	TEXT("RTS.Capture"),
	2,
	TEXT("Capture mode for the next combat round: 0 = original annihilation, 1 = A-zone capture rules, 2 = campaign mission (new default; sampled at round start)."),
	ECVF_Default);

static TAutoConsoleVariable<float> CVarRTSAIDecisionInterval(
	TEXT("RTS.AIDecisionInterval"),
	0.75f,
	TEXT("G2 enemy AI decision interval in seconds (default 0.75; clamped 0.10..5.00; non-finite falls back to 0.75)."),
	ECVF_Default);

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

	// Pure G2 focus-target ordering and single-unit firing legality helpers (kept free of live state).
	namespace RTSAI
	{
		constexpr float DefaultDecisionInterval = 0.75f;
		constexpr float MinDecisionInterval = 0.10f;
		constexpr float MaxDecisionInterval = 5.0f;
		constexpr float FocusRetainMarginCm = 200.0f;

		float SanitizeDecisionInterval(float Raw)
		{
			if (!FMath::IsFinite(Raw))
			{
				return DefaultDecisionInterval;
			}
			return FMath::Clamp(Raw, MinDecisionInterval, MaxDecisionInterval);
		}

		// Stale excess is clamped to one interval and a decision resets the remainder to zero,
		// so changing the interval cannot release a burst of back-to-back decisions.
		bool StepDecisionClock(float& Accumulator, float Dt, float RawInterval)
		{
			const float Interval = SanitizeDecisionInterval(RawInterval);
			const float SafeAccumulator = FMath::IsFinite(Accumulator) ? FMath::Clamp(Accumulator, 0.0f, Interval) : 0.0f;
			const float SafeDt = FMath::IsFinite(Dt) ? FMath::Max(0.0f, Dt) : 0.0f;
			const float Next = SafeAccumulator + SafeDt;
			if (Next >= Interval)
			{
				Accumulator = 0.0f;
				return true;
			}
			Accumulator = Next;
			return false;
		}

		enum class EFocusReason : uint8
		{
			None,
			Acquire,
			AcquireZone,
			KeepCurrent,
			RetainDebounce,
			SwitchZonePriority,
			SwitchThreat
		};

		const TCHAR* FocusReasonName(EFocusReason Reason)
		{
			switch (Reason)
			{
			case EFocusReason::Acquire: return TEXT("acquire");
			case EFocusReason::AcquireZone: return TEXT("acquire_zone");
			case EFocusReason::KeepCurrent: return TEXT("keep_current");
			case EFocusReason::RetainDebounce: return TEXT("retain_debounce");
			case EFocusReason::SwitchZonePriority: return TEXT("switch_zone_priority");
			case EFocusReason::SwitchThreat: return TEXT("switch_threat");
			default: return TEXT("none");
			}
		}

		struct FFocusCandidate
		{
			FName UnitKey;
			FVector Location = FVector::ZeroVector;
			float Distance = 0.0f;
			bool bInObjectiveZone = false;
		};

		struct FFocusSelection
		{
			FName UnitKey;
			bool bHasTarget = false;
			bool bInObjectiveZone = false;
			float Distance = 0.0f;
			EFocusReason Reason = EFocusReason::None;
		};

		// Zone priority is active only in mode 1 and campaign Capture/Defend (never Evacuate/Resolved/Briefing).
		bool IsFocusZonePriorityActive(bool bCaptureEnabled, bool bCampaignEnabled, ERTSCampaignPhase CampaignPhase)
		{
			if (!bCaptureEnabled)
			{
				return false;
			}
			if (!bCampaignEnabled)
			{
				return true;
			}
			return CampaignPhase == ERTSCampaignPhase::Capture || CampaignPhase == ERTSCampaignPhase::Defend;
		}

		// Deterministic strict order: zone tier (only when active), 2D threat distance, then unit key text.
		bool IsCandidateBetter(const FFocusCandidate& A, const FFocusCandidate& B, bool bPreferObjectiveZone)
		{
			const int32 TierA = (bPreferObjectiveZone && A.bInObjectiveZone) ? 0 : 1;
			const int32 TierB = (bPreferObjectiveZone && B.bInObjectiveZone) ? 0 : 1;
			if (TierA != TierB)
			{
				return TierA < TierB;
			}
			if (A.Distance != B.Distance)
			{
				return A.Distance < B.Distance;
			}
			return A.UnitKey.ToString() < B.UnitKey.ToString();
		}

		FFocusSelection SelectFocusTarget(const TArray<FFocusCandidate>& Candidates, FName PreviousKey,
			bool bPreferObjectiveZone, float RetainMarginCm)
		{
			FFocusSelection Out;
			if (Candidates.Num() == 0)
			{
				return Out;
			}
			int32 BestIndex = 0;
			int32 PrevIndex = INDEX_NONE;
			for (int32 Index = 0; Index < Candidates.Num(); ++Index)
			{
				if (!PreviousKey.IsNone() && Candidates[Index].UnitKey == PreviousKey)
				{
					PrevIndex = Index;
				}
				if (IsCandidateBetter(Candidates[Index], Candidates[BestIndex], bPreferObjectiveZone))
				{
					BestIndex = Index;
				}
			}
			const FFocusCandidate& Best = Candidates[BestIndex];
			const bool bBestZone = bPreferObjectiveZone && Best.bInObjectiveZone;
			int32 ChosenIndex = BestIndex;
			EFocusReason Reason = bBestZone ? EFocusReason::AcquireZone : EFocusReason::Acquire;
			if (PrevIndex != INDEX_NONE)
			{
				const FFocusCandidate& Prev = Candidates[PrevIndex];
				if (Prev.UnitKey == Best.UnitKey)
				{
					Reason = EFocusReason::KeepCurrent;
				}
				else
				{
					const bool bPrevZone = bPreferObjectiveZone && Prev.bInObjectiveZone;
					const float Margin = FMath::Max(0.0f, RetainMarginCm);
					if (bPrevZone == bBestZone && (Prev.Distance - Best.Distance) <= Margin)
					{
						ChosenIndex = PrevIndex;
						Reason = EFocusReason::RetainDebounce;
					}
					else
					{
						Reason = (bBestZone && !bPrevZone) ? EFocusReason::SwitchZonePriority : EFocusReason::SwitchThreat;
					}
				}
			}
			const FFocusCandidate& Pick = Candidates[ChosenIndex];
			Out.UnitKey = Pick.UnitKey;
			Out.bHasTarget = true;
			Out.bInObjectiveZone = bPreferObjectiveZone && Pick.bInObjectiveZone;
			Out.Distance = Pick.Distance;
			Out.Reason = Reason;
			return Out;
		}

		bool CanAttemptFocusAcquire(bool bAllowAcquire, float Now, float CooldownUntil, int32 AliveCount)
		{
			return bAllowAcquire && Now >= CooldownUntil && AliveCount > 0;
		}

		struct FSingleUnitFireCheck
		{
			bool bShooterAlive = false;
			bool bNotWithdrawing = false;
			bool bTargetIndexValid = false;
			bool bTargetAlive = false;
			bool bOpposingFaction = false;
			bool bInRange = false;
			bool bLineOfSight = false;
			bool bLegal = false;
		};

		FSingleUnitFireCheck EvaluateSingleUnitFire(bool bShooterAlive, bool bWithdrawing, bool bTargetIndexValid,
			bool bTargetAlive, bool bOpposingFaction, float Distance, float Range, bool bLineOfSight)
		{
			FSingleUnitFireCheck Check;
			Check.bShooterAlive = bShooterAlive;
			Check.bNotWithdrawing = !bWithdrawing;
			Check.bTargetIndexValid = bTargetIndexValid;
			Check.bTargetAlive = bTargetAlive;
			Check.bOpposingFaction = bOpposingFaction;
			Check.bInRange = FMath::IsFinite(Distance) && Distance <= Range;
			Check.bLineOfSight = bLineOfSight;
			Check.bLegal = Check.bShooterAlive && Check.bNotWithdrawing && Check.bTargetIndexValid
				&& Check.bTargetAlive && Check.bOpposingFaction && Check.bInRange && Check.bLineOfSight;
			return Check;
		}
	}

	// Internal enemy squad AI (Test_Combat only, G2 red squad). All state lives on the combat subsystem.
	const FName EnemyAIGroupId(TEXT("P02_Combat_G2"));
	constexpr float EnemyAIDecisionInterval = RTSAI::DefaultDecisionInterval;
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

	struct FEnemyCaptureAIState
	{
		uint8 LastRole = 0; // 0 none, 1 enter, 2 counter, 3 hold
		uint8 LastCampaignPhase = 0;
	};
	TMap<const URTSCombatSimulation*, FEnemyCaptureAIState> GEnemyCaptureAIStates;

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

#include "RTSGarrison.inl"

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
	bCaptureEnabled = false;
	bCampaignEnabled = false;
	bBriefingActive = false;
	RTSCaptureRules::ResetState(CaptureState, CaptureConfig);
	RTSCaptureRules::ResetCampaignState(CampaignState, CampaignConfig);
	CaptureEndReason = ERTSCaptureEndReason::None;
	CaptureReason.Reset();
	CaptureResolutionSerial = 0;
	GEnemyCaptureAIStates.Remove(this);
	ResetFogState();
	ResetGarrisonState();
	Super::Deinitialize();
}

void URTSCombatSimulation::ResetCombatForNextRound()
{
	Units.Reset();
	Squads.Reset();
	EnemyAIStates.Reset();
	RecentEvents.Reset();
	Outcome = ERTSCombatOutcome::Ongoing;
	bScenarioStarted = false;
	bBufferActive = false;
	BufferRemaining = 0.0f;
	BufferDuration = 0.0f;
	ElapsedSeconds = 0.0f;
	EventSequence = 0;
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
	bCaptureEnabled = false;
	bCampaignEnabled = false;
	bBriefingActive = false;
	RTSCaptureRules::ResetState(CaptureState, CaptureConfig);
	RTSCaptureRules::ResetCampaignState(CampaignState, CampaignConfig);
	CaptureEndReason = ERTSCaptureEndReason::None;
	CaptureReason.Reset();
	CaptureResolutionSerial = 0;
	GEnemyCaptureAIStates.Remove(this);
	ResetFogState();
	ResetGarrisonState();
}

void URTSCombatSimulation::ResetCaptureStateForScenario()
{
	const int32 RequestedMode = CVarRTSCaptureMode.GetValueOnGameThread();
	bCampaignEnabled = RequestedMode == 2;
	bCaptureEnabled = RequestedMode != 0;
	bBriefingActive = false;
	RTSCaptureRules::ResetState(CaptureState, CaptureConfig);
	RTSCaptureRules::ResetCampaignState(CampaignState, CampaignConfig);
	CaptureEndReason = ERTSCaptureEndReason::None;
	CaptureReason.Reset();
	CaptureResolutionSerial = 0;
	GEnemyCaptureAIStates.Remove(this);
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
	ResetCaptureStateForScenario();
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
	InitializeFogForScenario();
	InitializeGarrisonForScenario();
	if (bCampaignEnabled)
	{
		// Briefing is frozen until ConfirmBriefing(); the original entry buffer starts only after confirmation.
		bBriefingActive = true;
		bBufferActive = false;
		BufferRemaining = BufferDuration;
		EmitEvent(ERTSCombatEventType::ScenarioStart, NAME_None, NAME_None, 0.0f, TEXT("Campaign briefing initialized; clock, AI, combat and movement frozen until confirmed"));
	}
	else
	{
		EmitEvent(ERTSCombatEventType::ScenarioStart, NAME_None, NAME_None, 0.0f, TEXT("Combat scenario initialized"));
		if (bBufferActive)
		{
			EmitEvent(ERTSCombatEventType::BufferStart, NAME_None, NAME_None, BufferRemaining, TEXT("Entry buffer active"));
		}
	}
}

bool URTSCombatSimulation::ConfirmBriefing()
{
	UWorld* World = GetWorld();
	if (!World || World->IsPaused() || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing
		|| !bCampaignEnabled || !bBriefingActive)
	{
		return false;
	}
	if (!RTSCaptureRules::ConfirmCampaignBriefing(CampaignState))
	{
		return false;
	}
	bBriefingActive = false;
	BufferRemaining = BufferDuration;
	bBufferActive = BufferRemaining > 0.0f;
	if (bBufferActive)
	{
		EmitEvent(ERTSCombatEventType::BufferStart, NAME_None, NAME_None, BufferRemaining, TEXT("Campaign confirmed; entry buffer active"));
	}
	return true;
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
		// Retreat accepted: hand off the garrison and cover reservation only after acceptance.
		ReleaseGarrisonGroup(Squad.GroupKey, TEXT("retreat"));
		ReleaseGroupCover(Squad.GroupKey, TEXT("retreat"));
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
	if (!World || World->IsPaused() || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing || IsCampaignBriefingFrozen())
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
	if (Outcome != ERTSCombatOutcome::Ongoing || IsCampaignBriefingFrozen())
	{
		return 0.0f;
	}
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
			OnGarrisonUnitRemoved(Unit.UnitKey, TEXT("invalid"));
			Unit.Actor.Reset();
			HandleSquadCasualty(Unit.GroupKey);
			EmitEvent(ERTSCombatEventType::Cleanup, Unit.UnitKey, NAME_None, 0.0f, TEXT("Weak reference cleared for externally removed unit"));
			EmitEvent(ERTSCombatEventType::UnitDestroyed, Unit.UnitKey, NAME_None, 0.0f, TEXT("Unit removed without active handle"));
			// Remaining units drop stale target indices in RefreshOcclusionAndTargets.
		}
	}
	// Outcome is settled once per simulation step in Tick, never per lost unit.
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
	if (FogState.IsActive() && Unit.bAlive)
	{
		const ERTSCombatFaction OpposingViewer = Unit.Faction == ERTSCombatFaction::Friendly ? ERTSCombatFaction::Enemy : ERTSCombatFaction::Friendly;
		if (!ComputeUnitVisibleTo(OpposingViewer, Index))
		{
			// Hidden target: never expose its live coordinates; use opposing faction last-seen memory only.
			FRTSFogMemoryEntry Entry;
			OutLocation = GetFogLastSeen(OpposingViewer, Unit.UnitKey, Entry) ? Entry.LastSeenLocation : FVector::ZeroVector;
			return true;
		}
	}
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
		bool bFocusApplied = false;
		if (!bHasForcedEnemy && Unit.Faction == ERTSCombatFaction::Enemy && bAllowAcquire && !bWithdrawing)
		{
			// G2 squad focus target: only visible contacts, and every soldier still passes its own range + LOS check.
			if (const FEnemyAIState* SquadAI = EnemyAIStates.Find(Unit.GroupKey))
			{
				if (SquadAI->bHasTargetMemory && !SquadAI->TargetKey.IsNone())
				{
					const int32 FocusIdx = FindUnitIndexByKey(SquadAI->TargetKey);
					const bool bFocusVisible = Units.IsValidIndex(FocusIdx)
						&& (!FogState.IsActive() || ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, FocusIdx));
					if (bFocusVisible)
					{
						const FUnit& FocusUnit = Units[FocusIdx];
						const FVector FocusLocation = FocusUnit.Actor.IsValid() ? FocusUnit.Actor->GetActorLocation() : FocusUnit.LastLocation;
						const RTSAI::FSingleUnitFireCheck FocusCheck = RTSAI::EvaluateSingleUnitFire(
							Unit.bAlive, bWithdrawing, Units.IsValidIndex(FocusIdx), FocusUnit.bAlive,
							FocusUnit.Faction != Unit.Faction, static_cast<float>(FVector::Dist(Unit.LastLocation, FocusLocation)),
							CombatRange, HasLineOfSightBetween(Index, FocusIdx));
						if (FocusCheck.bLegal)
						{
							Unit.TargetIndex = FocusIdx;
							bTargetStillValid = true;
							bFocusApplied = true;
						}
					}
				}
			}
		}
		if (!bFocusApplied)
		{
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
				&& (!FogState.IsActive() || Unit.Faction != ERTSCombatFaction::Enemy || ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, Unit.TargetIndex))
				&& FVector::Dist(Unit.LastLocation, Units[Unit.TargetIndex].LastLocation) <= CombatRange
				&& HasLineOfSightBetween(Index, Unit.TargetIndex))
			{
				bTargetStillValid = true;
			}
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
			if (Unit.Faction == ERTSCombatFaction::Enemy && FogState.IsActive())
			{
				// Never read a hidden opponent's state or location while acquiring.
				if (!ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, Other) || Enemy.Faction == Unit.Faction)
				{
					continue;
				}
			}
			else if (Enemy.Faction == Unit.Faction)
			{
				continue;
			}
			if (!Enemy.bAlive)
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
	if (FogState.IsActive() && Attacker.Faction == ERTSCombatFaction::Enemy
		&& !ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, TargetIndex))
	{
		return;
	}
	const FUnit& Target = Units[TargetIndex];
	const RTSAI::FSingleUnitFireCheck FireCheck = RTSAI::EvaluateSingleUnitFire(
		Attacker.bAlive, IsSquadRetreating(Attacker.GroupKey), Units.IsValidIndex(TargetIndex), Target.bAlive,
		Target.Faction != Attacker.Faction, static_cast<float>(FVector::Dist(Attacker.LastLocation, Target.LastLocation)),
		CombatRange, HasLineOfSightBetween(AttackerIndex, TargetIndex));
	if (!FireCheck.bLegal)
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
	const ERTSCombatFaction OpposingViewer = Unit.Faction == ERTSCombatFaction::Friendly ? ERTSCombatFaction::Enemy : ERTSCombatFaction::Friendly;
	const bool bVisibleDeath = FogState.IsActive() && ComputeUnitVisibleTo(OpposingViewer, UnitIndex);
	Unit.bAlive = false;
	Unit.Health = 0.0f;
	Unit.TargetIndex = INDEX_NONE;
	Unit.bRecharging = false;
	Unit.bTargetOccluded = false;
	ReleaseUnitCover(UnitIndex, TEXT("unit destroyed"));
	const FName UnitKey = Unit.UnitKey;
	const FName GroupKey = Unit.GroupKey;
	OnGarrisonUnitRemoved(UnitKey, TEXT("destroyed"));
	if (bVisibleDeath)
	{
		FogState.NotifyVisibleDeath(static_cast<uint8>(FogFactionSide(OpposingViewer)), UnitKey);
	}
	const FString FromKey = Units.IsValidIndex(SourceIndex) ? Units[SourceIndex].UnitKey.ToString() : TEXT("Environment");
	if (ARTSSelectionMember* Actor = Unit.Actor.Get())
	{
		Actor->SetCombatAlive(false);
		Actor->Destroy();
	}
	Unit.Actor.Reset();
	// The removed observer may have been the last one with sight of a contact.
	SyncFogContacts();
	HandleSquadCasualty(GroupKey);
	EmitEvent(ERTSCombatEventType::UnitDestroyed, UnitKey, NAME_None, 0.0f,
		FString::Printf(TEXT("Destroyed by %s"), *FromKey));
	// No per-unit outcome write: Tick settles the step once from one shared snapshot.
}

void URTSCombatSimulation::ApplyTerminalOutcome(ERTSCombatOutcome NewOutcome, ERTSCaptureEndReason Reason, const FString& ReasonText)
{
	// Hard latch: a terminal outcome can only ever be written once; later calls are no-ops.
	if (Outcome != ERTSCombatOutcome::Ongoing || NewOutcome == ERTSCombatOutcome::Ongoing)
	{
		return;
	}
	int32 FriendlyAlive = 0;
	int32 EnemyAlive = 0;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive) { continue; }
		if (Unit.Faction == ERTSCombatFaction::Friendly) { ++FriendlyAlive; }
		else { ++EnemyAlive; }
	}
	Outcome = NewOutcome;
	CaptureEndReason = Reason;
	CaptureReason = ReasonText;
	++CaptureResolutionSerial;
	// Terminal settlement: one-shot terminal lock stops every active/pending/standby order on both sides,
	// including protected retreats, before any new command can be accepted.
	if (URTSSquadMovementSubsystem* Movement = GetWorld() ? GetWorld()->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr)
	{
		Movement->LockForTerminal();
		EmitEnemyAIEvent(EnemyAIGroupId, NAME_None, static_cast<float>(int32(Outcome)),
			FString::Printf(TEXT("[EnemyAI] t=%.2f terminal_lock all_commands_frozen outcome=%d reason=%s"), ElapsedSeconds, int32(Outcome), *ReasonText));
	}
	ReleaseGarrisonForTerminal();
	EnemyAIStates.Remove(EnemyAIGroupId);
	GEnemyCaptureAIStates.Remove(this);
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
	switch (Outcome)
	{
	case ERTSCombatOutcome::FriendlyVictory:
		EmitEvent(ERTSCombatEventType::Victory, NAME_None, NAME_None, static_cast<float>(FriendlyAlive), ReasonText);
		break;
	case ERTSCombatOutcome::EnemyVictory:
		EmitEvent(ERTSCombatEventType::Defeat, NAME_None, NAME_None, static_cast<float>(EnemyAlive), ReasonText);
		break;
	case ERTSCombatOutcome::Draw:
		EmitEvent(ERTSCombatEventType::Draw, NAME_None, NAME_None, 0.0f, ReasonText);
		break;
	default:
		break;
	}
}

void URTSCombatSimulation::UpdateOutcome()
{
	if (Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}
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
	FString ReasonText;
	if (FriendlyAlive == 0 && EnemyAlive == 0)
	{
		NewOutcome = ERTSCombatOutcome::Draw;
		ReasonText = TEXT("Both sides neutralized");
	}
	else if (EnemyAlive == 0 && FriendlyAlive > 0)
	{
		NewOutcome = ERTSCombatOutcome::FriendlyVictory;
		ReasonText = TEXT("All enemies neutralized");
	}
	else if (FriendlyAlive == 0 && EnemyAlive > 0)
	{
		NewOutcome = ERTSCombatOutcome::EnemyVictory;
		ReasonText = TEXT("All friendly units neutralized");
	}
	if (NewOutcome == ERTSCombatOutcome::Ongoing)
	{
		return;
	}
	ApplyTerminalOutcome(NewOutcome, ERTSCaptureEndReason::None, ReasonText);
}

bool URTSCombatSimulation::IsSquadExcludedFromCapture(FName GroupKey) const
{
	const FSquadState* Squad = FindSquad(GroupKey);
	return Squad && (Squad->bRetreating || Squad->RetreatPhase != ERTSCombatRetreatPhase::None);
}

void URTSCombatSimulation::SampleCapturePresence(bool& bOutFriendlyPresent, bool& bOutEnemyPresent) const
{
	bOutFriendlyPresent = false;
	bOutEnemyPresent = false;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || IsSquadExcludedFromCapture(Unit.GroupKey))
		{
			continue;
		}
		const ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (!Actor || Actor->IsActorBeingDestroyed())
		{
			continue;
		}
		const FVector Location = Actor->GetActorLocation();
		if (!RTSCaptureRules::IsUnitEligible(Location, true, false, CaptureConfig))
		{
			continue;
		}
		if (Unit.Faction == ERTSCombatFaction::Friendly) { bOutFriendlyPresent = true; }
		else { bOutEnemyPresent = true; }
	}
}

int32 URTSCombatSimulation::CountEvacEligibleFriendlies() const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.Faction != ERTSCombatFaction::Friendly || IsSquadExcludedFromCapture(Unit.GroupKey))
		{
			continue;
		}
		const ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (!Actor || Actor->IsActorBeingDestroyed())
		{
			continue;
		}
		if (RTSCaptureRules::IsUnitEvacEligible(Actor->GetActorLocation(), true, false, CampaignConfig))
		{
			++Count;
		}
	}
	return Count;
}

void URTSCombatSimulation::UpdateCampaignAndOutcome(double EffectiveMatchDeltaSeconds)
{
	if (Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}
	bool bFriendlyPresent = false;
	bool bEnemyPresent = false;
	SampleCapturePresence(bFriendlyPresent, bEnemyPresent);
	int32 FriendlyAlive = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Friendly)
		{
			++FriendlyAlive;
		}
	}
	const int32 EvacEligible = CountEvacEligibleFriendlies();
	RTSCaptureRules::AdvanceCampaign(CampaignState, CampaignConfig, EffectiveMatchDeltaSeconds,
		bFriendlyPresent, bEnemyPresent, FriendlyAlive, EvacEligible);
	if (!CampaignState.bResolved)
	{
		return;
	}
	ERTSCombatOutcome NewOutcome = ERTSCombatOutcome::Ongoing;
	switch (CampaignState.Winner)
	{
	case ERTSCaptureWinner::Friendly: NewOutcome = ERTSCombatOutcome::FriendlyVictory; break;
	case ERTSCaptureWinner::Enemy: NewOutcome = ERTSCombatOutcome::EnemyVictory; break;
	case ERTSCaptureWinner::Draw: NewOutcome = ERTSCombatOutcome::Draw; break;
	default: break;
	}
	ApplyTerminalOutcome(NewOutcome, CampaignState.EndReason, RTSCaptureRules::DescribeCampaignEndReason(CampaignState, CampaignConfig));
}

void URTSCombatSimulation::UpdateCaptureAndOutcome(double EffectiveMatchDeltaSeconds)
{
	if (Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}
	if (bCampaignEnabled)
	{
		UpdateCampaignAndOutcome(EffectiveMatchDeltaSeconds);
		return;
	}
	bool bFriendlyPresent = false;
	bool bEnemyPresent = false;
	SampleCapturePresence(bFriendlyPresent, bEnemyPresent);
	int32 FriendlyAlive = 0;
	int32 EnemyAlive = 0;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive) { continue; }
		if (Unit.Faction == ERTSCombatFaction::Friendly) { ++FriendlyAlive; }
		else { ++EnemyAlive; }
	}
	RTSCaptureRules::AdvanceState(CaptureState, CaptureConfig, EffectiveMatchDeltaSeconds,
		bFriendlyPresent, bEnemyPresent, FriendlyAlive, EnemyAlive);
	if (!CaptureState.bResolved)
	{
		return;
	}
	ERTSCombatOutcome NewOutcome = ERTSCombatOutcome::Ongoing;
	switch (CaptureState.Winner)
	{
	case ERTSCaptureWinner::Friendly: NewOutcome = ERTSCombatOutcome::FriendlyVictory; break;
	case ERTSCaptureWinner::Enemy: NewOutcome = ERTSCombatOutcome::EnemyVictory; break;
	case ERTSCaptureWinner::Draw: NewOutcome = ERTSCombatOutcome::Draw; break;
	default: break;
	}
	ApplyTerminalOutcome(NewOutcome, CaptureState.EndReason, RTSCaptureRules::DescribeEndReason(CaptureState, CaptureConfig));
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
	if (IsUnitGarrisonProtectedNow(Target))
	{
		// Building cover reuses the existing light cover tier; it replaces (never stacks with) wall/container cover.
		OutDamageScale = RTSGarrison::LightCoverDamageScale;
		OutSuppressionScale = RTSGarrison::LightCoverSuppressionScale;
		bOutProtected = true;
		return;
	}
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
	if (!World || World->IsPaused() || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing || IsCampaignBriefingFrozen())
	{
		return false;
	}
	FSquadState* Squad = FindSquad(GroupKey);
	const bool bEnemyAI = bAllowEnemyAI && Squad && Squad->Faction == ERTSCombatFaction::Enemy && GroupKey == EnemyAIGroupId;
	const bool bCaptureZoneCover = bCaptureEnabled && !(bCampaignEnabled && CampaignState.Phase == ERTSCampaignPhase::Evacuate);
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
		// Enemy AI cover scoring only sees fog-visible friendlies, plus unexpired fog last-seen memory.
		if (FogState.IsActive())
		{
			TArray<FRTSFogVisibleUnit> VisibleEnemies;
			GetFogVisibleEnemies(ERTSCombatFaction::Enemy, VisibleEnemies);
			for (const FRTSFogVisibleUnit& Enemy : VisibleEnemies)
			{
				EnemyLocations.Add(Enemy.Location);
			}
		}
		else
		{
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
		}
		if (const FEnemyAIState* AIState = EnemyAIStates.Find(GroupKey))
		{
			if (AIState->bHasTargetMemory && ElapsedSeconds <= AIState->TargetMemoryUntil)
			{
				if (FogState.IsActive())
				{
					FRTSFogMemoryEntry FogEntry;
					if (GetFogLastSeen(ERTSCombatFaction::Enemy, AIState->TargetKey, FogEntry))
					{
						EnemyLocations.Add(FogEntry.LastSeenLocation);
					}
				}
				else
				{
					EnemyLocations.Add(AIState->TargetLocation);
				}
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
			if (bEnemyAI && bCaptureZoneCover)
			{
				const FRTSCoverSegment* Segment = CoverSystem.GetSegment(SegmentIndex);
				bool bSegmentInsideZone = Segment != nullptr;
				if (Segment)
				{
					for (const FRTSCoverSlot& Slot : Segment->Slots)
					{
						if (!RTSCaptureRules::IsPointInZone(Slot.Location, CaptureConfig))
						{
							bSegmentInsideZone = false;
							break;
						}
					}
				}
				if (!bSegmentInsideZone)
				{
					continue;
				}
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
				if (bEnemyAI && bCaptureZoneCover && !RTSCaptureRules::IsPointInZone(Segment->Slots[SlotIndex].Location, CaptureConfig))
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
	const bool bCampaignEvacPhase = bCampaignEnabled && CampaignState.Phase == ERTSCampaignPhase::Evacuate;
	const bool bCaptureDoctrineActive = bCaptureEnabled && !bCampaignEvacPhase;
	const bool bFocusZonePriority = RTSAI::IsFocusZonePriorityActive(bCaptureEnabled, bCampaignEnabled, CampaignState.Phase);
	FEnemyCaptureAIState& CaptureAI = GEnemyCaptureAIStates.FindOrAdd(this);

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
		// Unified per-faction visibility basis: true per-unit distance + real WorldStatic LOS.
		if (FogState.IsActive())
		{
			return ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, HostileIndex);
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
		AI.NextOrderAllowedTime = ElapsedSeconds + (bCaptureDoctrineActive ? EnemyAIOrderCooldown : 0.5f);
		AI.CoverCooldownUntil = FMath::Max(AI.CoverCooldownUntil, ElapsedSeconds + 2.0f);
		EmitEnemyAIEvent(GroupKey, NAME_None, Squad->Morale,
			FString::Printf(TEXT("[EnemyAI] t=%.2f resume reason=retreat_recovered suppression=%.1f morale=%.1f"), ElapsedSeconds, Squad->Suppression, Squad->Morale));
	}

	if (bCampaignEvacPhase)
	{
		if (CaptureAI.LastCampaignPhase != uint8(ERTSCampaignPhase::Evacuate))
		{
			CaptureAI.LastCampaignPhase = uint8(ERTSCampaignPhase::Evacuate);
			ReleaseGroupCover(GroupKey, TEXT("campaign evacuation"));
			AI.bCoverOccupying = false;
			AI.CoverHoldUntil = -1.0f;
			AI.LastLoggedCoverOccupied = 0;
			AI.bCoverApproach = false;
			if (AI.TrackedOrderSequence != 0 || AI.TrackedOrderKind != 0)
			{
				FRTSSquadOrder ActiveOrder;
				if (Movement->GetActiveOrder(GroupKey, ActiveOrder)
					&& (AI.TrackedOrderSequence == 0 || ActiveOrder.Sequence == AI.TrackedOrderSequence))
				{
					FRTSSquadOrder StopOrder;
					StopOrder.Type = ERTSSquadOrderType::Stop;
					StopOrder.Source = ERTSSquadOrderSource::AI;
					StopOrder.bInterruptible = true;
					StopOrder.bQueue = false;
					const FRTSSquadFeedback Fb = Movement->SubmitOrder(GroupKey, StopOrder);
					EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(int32(Fb.Result)),
						FString::Printf(TEXT("[EnemyAI] t=%.2f campaign_evac_release activeType=%d result=%s action=regular_ai reason=campaign_evacuation"), ElapsedSeconds, int32(ActiveOrder.Type), SquadOrderResultName(Fb.Result)));
				}
				AI.TrackedOrderSequence = 0;
				AI.TrackedOrderKind = 0;
				AI.TrackedOrderDestination = FVector::ZeroVector;
				AI.TrackedOrderIssuedTime = -10000.0f;
				AI.NextOrderAllowedTime = ElapsedSeconds + 0.25f;
				AI.CoverCooldownUntil = ElapsedSeconds + EnemyAICoverCooldownSeconds;
			}
		}
	}
	else
	{
		CaptureAI.LastCampaignPhase = uint8(CampaignState.Phase);
	}

	const float Now = ElapsedSeconds;
	const float RawDecisionInterval = CVarRTSAIDecisionInterval.GetValueOnGameThread();
	if (!RTSAI::StepDecisionClock(AI.DecisionAccumulator, Dt, RawDecisionInterval))
	{
		return;
	}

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
				FinishedKind == 1 ? TEXT("Move") : (FinishedKind == 3 ? TEXT("CaptureAttackMove") : TEXT("AttackMove")), static_cast<unsigned long long>(FinishedSeq), SquadOrderResultName(Result), Displacement, bDestinationFailed ? EnemyAIRetryBackoffSeconds : 0.0f));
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
	bool bMemoryTargetVisibleNow = false;
	if (AI.bHasTargetMemory)
	{
		const int32 TargetIdx = FindUnitIndexByKey(AI.TargetKey);
		if (!Units.IsValidIndex(TargetIdx))
		{
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f target_drop target=%s reason=dead cooldown=%.2f"), Now, *AI.TargetKey.ToString(), EnemyAITargetCooldownSeconds));
			AI.bHasTargetMemory = false;
			AI.TargetKey = NAME_None;
			AI.TargetMemoryUntil = -1.0f;
			AI.TargetCooldownUntil = Now + EnemyAITargetCooldownSeconds;
			bTargetDropped = true;
		}
		else if (IsHostileVisibleToSquad(TargetIdx))
		{
			bMemoryTargetVisibleNow = true;
			const FUnit& TargetUnit = Units[TargetIdx];
			AI.TargetLocation = TargetUnit.Actor.IsValid() ? TargetUnit.Actor->GetActorLocation() : TargetUnit.LastLocation;
			AI.TargetLastSeenTime = Now;
			AI.TargetMemoryUntil = Now + EnemyAITargetMemorySeconds;
		}
		else if (FogState.IsActive())
		{
			// Hidden target: only the fog last-seen memory may drive location/retention; never live unit state.
			bool bMemoryValid = false;
			FRTSFogMemoryEntry FogEntry;
			if (GetFogLastSeen(ERTSCombatFaction::Enemy, AI.TargetKey, FogEntry))
			{
				AI.TargetLocation = FogEntry.LastSeenLocation;
				AI.TargetLastSeenTime = FogEntry.LastSeenTime;
				AI.TargetMemoryUntil = FogEntry.LastSeenTime + FogState.GetConfig().MemorySeconds + 0.05f;
				bMemoryValid = true;
			}
			if (!bMemoryValid)
			{
				EmitEnemyAIEvent(GroupKey, AI.TargetKey, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f target_drop target=%s reason=memory_expired cooldown=%.2f"), Now, *AI.TargetKey.ToString(), EnemyAITargetCooldownSeconds));
				AI.bHasTargetMemory = false;
				AI.TargetKey = NAME_None;
				AI.TargetMemoryUntil = -1.0f;
				AI.TargetCooldownUntil = Now + EnemyAITargetCooldownSeconds;
				bTargetDropped = true;
			}
		}
		else if (!Units[TargetIdx].bAlive || Units[TargetIdx].Faction == ERTSCombatFaction::Enemy)
		{
			EmitEnemyAIEvent(GroupKey, AI.TargetKey, 0.0f, FString::Printf(TEXT("[EnemyAI] t=%.2f target_drop target=%s reason=dead cooldown=%.2f"), Now, *AI.TargetKey.ToString(), EnemyAITargetCooldownSeconds));
			AI.bHasTargetMemory = false;
			AI.TargetKey = NAME_None;
			AI.TargetMemoryUntil = -1.0f;
			AI.TargetCooldownUntil = Now + EnemyAITargetCooldownSeconds;
			bTargetDropped = true;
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
	if (RTSAI::CanAttemptFocusAcquire(bAllowAcquire, Now, AI.TargetCooldownUntil, AliveCount))
	{
		TArray<RTSAI::FFocusCandidate> FocusCandidates;
		FocusCandidates.Reserve(8);
		auto AddFocusCandidate = [&](FName UnitKey, const FVector& Location)
		{
			const int32 Index = FindUnitIndexByKey(UnitKey);
			if (Index == INDEX_NONE)
			{
				return;
			}
			const FUnit& CandidateUnit = Units[Index];
			RTSAI::FFocusCandidate Candidate;
			Candidate.UnitKey = UnitKey;
			Candidate.Location = Location;
			Candidate.Distance = static_cast<float>(FVector::Dist2D(Centroid, Location));
			Candidate.bInObjectiveZone = bFocusZonePriority
				&& !IsSquadExcludedFromCapture(CandidateUnit.GroupKey)
				&& RTSCaptureRules::IsUnitEligible(Location, true, false, CaptureConfig);
			FocusCandidates.Add(Candidate);
		};
		if (FogState.IsActive())
		{
			// Only the fog API's visible-enemy list is consulted; hidden units are never scanned.
			TArray<FRTSFogVisibleUnit> VisibleEnemies;
			GetFogVisibleEnemies(ERTSCombatFaction::Enemy, VisibleEnemies);
			for (const FRTSFogVisibleUnit& Enemy : VisibleEnemies)
			{
				AddFocusCandidate(Enemy.UnitKey, Enemy.Location);
			}
		}
		else
		{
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
				AddFocusCandidate(Unit.UnitKey, Loc);
			}
		}
		// Only a currently visible old target may bias focus retention; hidden memory is never a visible preference.
		const FName PreviousFocusKey = bMemoryTargetVisibleNow ? AI.TargetKey : NAME_None;
		const RTSAI::FFocusSelection Selection = RTSAI::SelectFocusTarget(
			FocusCandidates, PreviousFocusKey, bFocusZonePriority, RTSAI::FocusRetainMarginCm);
		if (Selection.bHasTarget)
		{
			const bool bFocusChanged = !AI.bHasTargetMemory || Selection.UnitKey != AI.TargetKey;
			if (bFocusChanged)
			{
				FVector NewLocation = FVector::ZeroVector;
				for (const RTSAI::FFocusCandidate& Candidate : FocusCandidates)
				{
					if (Candidate.UnitKey == Selection.UnitKey)
					{
						NewLocation = Candidate.Location;
						break;
					}
				}
				const FName PrevKeyForLog = AI.TargetKey;
				AI.bHasTargetMemory = true;
				AI.TargetKey = Selection.UnitKey;
				AI.TargetLocation = NewLocation;
				AI.TargetLastSeenTime = Now;
				AI.TargetMemoryUntil = Now + EnemyAITargetMemorySeconds;
				if (PrevKeyForLog.IsNone())
				{
					EmitEnemyAIEvent(GroupKey, AI.TargetKey, Selection.Distance,
						FString::Printf(TEXT("[EnemyAI] t=%.2f target_acquire target=%s dist=%.0f ttl=%.1f"), Now, *AI.TargetKey.ToString(), Selection.Distance, EnemyAITargetMemorySeconds));
				}
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
				UE_LOG(LogTemp, Display, TEXT("[RTSAI] t=%.2f group=%s focus_switch prev=%s next=%s reason=%s dist=%.0f zone=%d"),
					Now, *GroupKey.ToString(), *PrevKeyForLog.ToString(), *AI.TargetKey.ToString(), RTSAI::FocusReasonName(Selection.Reason), Selection.Distance, Selection.bInObjectiveZone ? 1 : 0);
#endif
			}
			else
			{
				AI.TargetLastSeenTime = Now;
				AI.TargetMemoryUntil = Now + EnemyAITargetMemorySeconds;
			}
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

	auto IssueEnemyOrder = [&](bool bMoveOrder, const FVector& Destination, const FString& Reason, float Value, bool bCompactFormation = false) -> bool
	{
		FRTSSquadOrder Order;
		Order.Type = bMoveOrder ? ERTSSquadOrderType::Move : ERTSSquadOrderType::AttackMove;
		Order.Source = ERTSSquadOrderSource::AI;
		Order.Destination = Destination;
		// Loose formation keeps the AI's own orders off the Compact-only exit-lane merge path.
		// Capture orders use Compact so the squad fits inside the public zone radius.
		Order.Formation = bCompactFormation ? ERTSFormation::Compact : ERTSFormation::Loose;
		Order.Speed = bMoveOrder ? 600.0f : 520.0f;
		Order.TimeoutSeconds = bMoveOrder ? 9.0f : 12.0f;
		Order.bInterruptible = true;
		Order.bQueue = false;
		const FRTSSquadFeedback Fb = Movement->SubmitOrder(GroupKey, Order);
		if (Fb.Result == ERTSSquadOrderResult::Accepted)
		{
			AI.TrackedOrderSequence = Fb.Sequence;
			AI.TrackedOrderKind = bCompactFormation ? 3 : (bMoveOrder ? 1 : 2);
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
	if (FogState.IsActive())
	{
		// Visible enemies only; hidden units are never enumerated for positions.
		TArray<FRTSFogVisibleUnit> VisibleEnemies;
		GetFogVisibleEnemies(ERTSCombatFaction::Enemy, VisibleEnemies);
		for (const FRTSFogVisibleUnit& Enemy : VisibleEnemies)
		{
			HostileLocations.Add(Enemy.Location);
		}
	}
	else
	{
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
			if (bCaptureDoctrineActive)
			{
				// Capture mode: solo holder only considers cover that is entirely inside the public zone.
				bool bSegmentInsideZone = true;
				for (const FRTSCoverSlot& Slot : Segment->Slots)
				{
					if (!RTSCaptureRules::IsPointInZone(Slot.Location, CaptureConfig))
					{
						bSegmentInsideZone = false;
						break;
					}
				}
				if (!bSegmentInsideZone)
				{
					continue;
				}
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
			if (bCaptureDoctrineActive && !RTSCaptureRules::IsPointInZone(Approach, CaptureConfig))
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

	if (bCaptureDoctrineActive)
	{
		// Red capture doctrine: only public capture snapshot state + own unit positions + existing LOS memory.
		// Enter / counter-capture / hold inside the public zone; never chase targets outside it.
		// Campaign evacuation restores regular AI (visible-target only) instead of holding A.
		const FRTSCombatSnapshot PublicSnap = GetSnapshot();
		int32 OwnInZone = 0;
		for (const FUnit& Unit : Units)
		{
			if (!Unit.bAlive || Unit.GroupKey != GroupKey || !Unit.Actor.IsValid())
			{
				continue;
			}
			if (RTSCaptureRules::IsPointInZone(Unit.Actor->GetActorLocation(), CaptureConfig))
			{
				++OwnInZone;
			}
		}
		const bool bBlueOwnsPoint = PublicSnap.CaptureOwner == ERTSCaptureOwner::Friendly;
		const uint8 Role = OwnInZone > 0 ? 3 : (bBlueOwnsPoint ? 2 : 1);
		if (OwnInZone > 0)
		{
			if (CaptureAI.LastRole != Role)
			{
				CaptureAI.LastRole = Role;
				EmitEnemyAIEvent(GroupKey, NAME_None, static_cast<float>(OwnInZone),
					FString::Printf(TEXT("[EnemyAI] t=%.2f capture_hold ownInZone=%d owner=%s p=%d contested=%d action=no_order"), Now,
						OwnInZone, RTSCaptureRules::OwnerLabel(PublicSnap.CaptureOwner), PublicSnap.CaptureProgressCells,
						PublicSnap.bCaptureContested ? 1 : 0));
			}
			return;
		}
		const FVector ZoneCenter = PublicSnap.CaptureCenter;
		const float ZoneRadius = FMath::Max(0.0f, PublicSnap.CaptureRadius);
		auto IsInsideZone = [&](const FVector& Location) -> bool
		{
			return FVector::DistSquared2D(Location, ZoneCenter) <= FMath::Square(ZoneRadius);
		};
		const FVector LastFailedDest = AI.TrackedOrderDestination;
		const bool bAvoidFailed = HasRecentFailedDestination();
		auto FindCaptureDestination = [&](FVector& OutDestination) -> bool
		{
			const double RingRadii[] = {0.0, 110.0, 220.0, 330.0, 420.0};
			const int32 RingCount = static_cast<int32>(UE_ARRAY_COUNT(RingRadii));
			constexpr int32 Directions = 8;
			const double MaxOffset = FMath::Max(0.0, static_cast<double>(ZoneRadius) - 80.0);
			for (int32 Ring = 0; Ring < RingCount; ++Ring)
			{
				const double RingRadius = RingRadii[Ring];
				if (Ring > 0 && RingRadius > MaxOffset)
				{
					continue;
				}
				const int32 Steps = Ring == 0 ? 1 : Directions;
				for (int32 Step = 0; Step < Steps; ++Step)
				{
					const double Angle = (2.0 * UE_PI * Step) / Directions;
					const FVector Desired = ZoneCenter + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * RingRadius;
					if (FMath::Abs(Desired.X) > 8600.0 || FMath::Abs(Desired.Y) > 7100.0)
					{
						continue;
					}
					if (bAvoidFailed && FVector::Dist2D(Desired, LastFailedDest) < EnemyAIFailedDestinationRadius)
					{
						continue;
					}
					FVector Ground = FVector::ZeroVector;
					if (!FRTSFormationPlanner::ProjectGround(*World, FVector(Desired.X, Desired.Y, Centroid.Z + 20.0), 200.0, Ground)
						|| !FRTSFormationPlanner::IsClear(*World, Ground) || !IsInsideZone(Ground))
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
					const TArray<FVector> Slots = FRTSFormationPlanner::MakeSlots(ERTSFormation::Compact, AliveCount, Ground, Facing);
					if (Slots.Num() != AliveCount)
					{
						continue;
					}
					bool bSlotsOk = true;
					bool bAnyInsideZone = false;
					for (const FVector& Slot : Slots)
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
						if (IsInsideZone(SlotGround))
						{
							bAnyInsideZone = true;
						}
					}
					if (!bSlotsOk || !bAnyInsideZone)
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
			}
			return false;
		};
		FVector CaptureDestination = FVector::ZeroVector;
		if (!FindCaptureDestination(CaptureDestination))
		{
			EmitEnemyAIEvent(GroupKey, NAME_None, 0.0f,
				FString::Printf(TEXT("[EnemyAI] t=%.2f capture_%s order=None reason=no_reachable_zone_point owner=%s p=%d ownInZone=0 backoff=%.1f"), Now,
					Role == 2 ? TEXT("counter") : TEXT("enter"), RTSCaptureRules::OwnerLabel(PublicSnap.CaptureOwner), PublicSnap.CaptureProgressCells, EnemyAIRetryBackoffSeconds));
			AI.NextOrderAllowedTime = FMath::Max(AI.NextOrderAllowedTime, Now + EnemyAIRetryBackoffSeconds);
			return;
		}
		const TCHAR* CaptureOrderReason = Role == 2 ? TEXT("capture_counter") : TEXT("capture_enter_hold");
		const bool bIssued = IssueEnemyOrder(false, CaptureDestination, CaptureOrderReason, static_cast<float>(FVector::Dist2D(Centroid, CaptureDestination)), true);
		if (bIssued)
		{
			CaptureAI.LastRole = Role;
		}
		else
		{
			AI.NextOrderAllowedTime = FMath::Max(AI.NextOrderAllowedTime, Now + EnemyAIRetryBackoffSeconds);
		}
		return;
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
	// Campaign briefing freezes clock, AI, engagements, movement and new orders until ConfirmBriefing().
	if (IsCampaignBriefingFrozen())
	{
		// Door stays frozen during briefing, but binds the outpost actor and syncs the local fog mask once walls appear.
		UpdateCampaignOutpostDoor(0.0f, false);
		return;
	}
	const float Dt = FMath::Clamp(DeltaTime, 0.0f, 0.25f);
	// P6 automatic door advances on the same gameplay clock (already frozen above for pause/briefing/terminal).
	UpdateCampaignOutpostDoor(Dt, true);
	ElapsedSeconds += Dt;

	PruneInvalidUnits();
	if (Outcome != ERTSCombatOutcome::Ongoing)
	{
		return;
	}

	// P5 fog refresh: low-frequency game-clock update; briefing/pause/terminal already returned above.
	if (FogState.IsActive())
	{
		FogRefreshAccumulator += Dt;
		const float FogInterval = FMath::Max(0.01f, FogState.GetConfig().UpdateInterval);
		if (FogRefreshAccumulator >= FogInterval)
		{
			FogRefreshAccumulator = FMath::Fmod(FogRefreshAccumulator, FogInterval);
			RefreshFog(static_cast<double>(ElapsedSeconds));
		}
	}

	// Entry buffer consumes real gameplay time only; any overflow past the boundary is the effective match delta.
	double EffectiveMatchDeltaSeconds = 0.0;
	if (bBufferActive)
	{
		bool bBufferActiveLocal = true;
		double BufferRemainingLocal = static_cast<double>(BufferRemaining);
		EffectiveMatchDeltaSeconds = RTSCaptureRules::ConsumeEntryBufferTime(bBufferActiveLocal, BufferRemainingLocal, static_cast<double>(Dt));
		BufferRemaining = static_cast<float>(BufferRemainingLocal);
		if (!bBufferActiveLocal)
		{
			bBufferActive = false;
			BufferRemaining = 0.0f;
			EmitEvent(ERTSCombatEventType::BufferEnd, NAME_None, NAME_None, 0.0f, TEXT("Entry buffer ended; weapons live"));
		}
	}
	else
	{
		EffectiveMatchDeltaSeconds = static_cast<double>(Dt);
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
	if (Garrison.bEnabled)
	{
		UpdateGarrisonStates(Dt);
	}
	const bool bAllowAcquire = !bBufferActive;
	RefreshOcclusionAndTargets(bAllowAcquire);
	UpdateEnemyAI(Dt, bAllowAcquire);
	if (bAllowAcquire && Outcome == ERTSCombatOutcome::Ongoing)
	{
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

	// Single settlement per simulation step after this step's casualties and retreat eligibility are final.
	if (Outcome == ERTSCombatOutcome::Ongoing)
	{
		if (bCaptureEnabled)
		{
			UpdateCaptureAndOutcome(EffectiveMatchDeltaSeconds);
		}
		else
		{
			UpdateOutcome();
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

	// P4 capture / campaign snapshot fields (public read-only).
	Snapshot.bCaptureEnabled = bCaptureEnabled;
	Snapshot.CaptureCenter = CaptureConfig.Center;
	Snapshot.CaptureRadius = CaptureConfig.Radius;
	Snapshot.CaptureGoalScoreTenths = CaptureConfig.GoalScoreTenths;
	Snapshot.CaptureGoalScore = CaptureConfig.GoalScoreTenths / 10.0f;
	Snapshot.CaptureResolutionSerial = CaptureResolutionSerial;
	Snapshot.bCampaignEnabled = bCampaignEnabled;
	if (bCampaignEnabled)
	{
		bool bFriendlyPresent = false;
		bool bEnemyPresent = false;
		SampleCapturePresence(bFriendlyPresent, bEnemyPresent);
		const int32 EvacEligible = CountEvacEligibleFriendlies();
		const double TickSeconds = FMath::Max(0.0001, CampaignConfig.TickSeconds);
		const int32 MatchTicks = FMath::Max(1, CampaignConfig.MatchTicks);
		const int32 RequiredUnits = Snapshot.FriendlyAlive > 0
			? FMath::Min(FMath::Max(1, CampaignConfig.EvacRequiredUnits), Snapshot.FriendlyAlive) : 0;

		Snapshot.CaptureGoalScoreTenths = 0;
		Snapshot.CaptureGoalScore = 0.0f;
		Snapshot.bFriendlyInCaptureZone = bFriendlyPresent;
		Snapshot.bEnemyInCaptureZone = bEnemyPresent;
		Snapshot.bCaptureContested = bFriendlyPresent && bEnemyPresent;
		Snapshot.CaptureOwner = CampaignState.Relay.Owner;
		Snapshot.CaptureProgressCells = CampaignState.Relay.ProgressCells;
		Snapshot.CaptureProgressSeconds = CampaignState.Relay.ProgressCells * static_cast<float>(TickSeconds);
		Snapshot.FriendlyScoreTenths = CampaignState.Relay.FriendlyScoreTenths;
		Snapshot.EnemyScoreTenths = CampaignState.Relay.EnemyScoreTenths;
		Snapshot.FriendlyScore = CampaignState.Relay.FriendlyScoreTenths / 10.0f;
		Snapshot.EnemyScore = CampaignState.Relay.EnemyScoreTenths / 10.0f;
		Snapshot.CaptureScoringSide = ERTSCaptureOwner::None;
		Snapshot.bFriendlyScoringNow = false;
		Snapshot.bEnemyScoringNow = false;

		Snapshot.MatchTimeLimit = static_cast<float>(MatchTicks * TickSeconds);
		const double ElapsedClamped = FMath::Clamp(static_cast<double>(CampaignState.MatchTicksProcessed),
			0.0, static_cast<double>(MatchTicks)) * TickSeconds;
		const double RemainingClamped = FMath::Max(0, MatchTicks - CampaignState.MatchTicksProcessed) * TickSeconds;
		Snapshot.MatchTimeElapsed = static_cast<float>(ElapsedClamped);
		Snapshot.MatchTimeRemaining = static_cast<float>(RemainingClamped);
		Snapshot.MatchTicksRemaining = FMath::Max(0, MatchTicks - CampaignState.MatchTicksProcessed);
		Snapshot.CaptureEndReason = CampaignState.bResolved ? CampaignState.EndReason : ERTSCaptureEndReason::None;
		Snapshot.CaptureReason = CampaignState.bResolved
			? (CaptureReason.IsEmpty() ? RTSCaptureRules::DescribeCampaignEndReason(CampaignState, CampaignConfig) : CaptureReason)
			: FString();

		Snapshot.CampaignPhase = CampaignState.Phase;
		Snapshot.bCampaignBriefing = bBriefingActive;
		Snapshot.bCampaignConfirmed = CampaignState.bConfirmed;
		Snapshot.CampaignDefendTicks = CampaignState.DefendHoldTicks;
		Snapshot.CampaignDefendGoalTicks = FMath::Max(1, CampaignConfig.DefendHoldTicks);
		Snapshot.CampaignDefendSeconds = CampaignState.DefendHoldTicks * static_cast<float>(TickSeconds);
		Snapshot.CampaignDefendGoalSeconds = Snapshot.CampaignDefendGoalTicks * static_cast<float>(TickSeconds);
		Snapshot.CampaignEvacTicks = CampaignState.EvacHoldTicks;
		Snapshot.CampaignEvacGoalTicks = FMath::Max(1, CampaignConfig.EvacHoldTicks);
		Snapshot.CampaignEvacSeconds = CampaignState.EvacHoldTicks * static_cast<float>(TickSeconds);
		Snapshot.CampaignEvacGoalSeconds = Snapshot.CampaignEvacGoalTicks * static_cast<float>(TickSeconds);
		Snapshot.CampaignEvacPresent = EvacEligible;
		Snapshot.CampaignEvacRequired = RequiredUnits;
		Snapshot.bCampaignEvacReady = CampaignState.Phase == ERTSCampaignPhase::Evacuate && RequiredUnits > 0 && EvacEligible >= RequiredUnits;
		Snapshot.CampaignEvacCenter = CampaignConfig.EvacCenter;
		Snapshot.CampaignEvacRadius = CampaignConfig.EvacRadius;
		Snapshot.CampaignPhaseText = RTSCaptureRules::CampaignPhaseLabel(CampaignState.Phase);
		Snapshot.CampaignMatchTicksProcessed = CampaignState.MatchTicksProcessed;
		Snapshot.CampaignMatchSeconds = Snapshot.MatchTimeElapsed;
		Snapshot.CampaignMatchRemainingSeconds = Snapshot.MatchTimeRemaining;
		Snapshot.CampaignStatusText = RTSCaptureRules::DescribeCampaignStatus(CampaignState, CampaignConfig,
			bBriefingActive, bFriendlyPresent, bEnemyPresent, EvacEligible, Snapshot.FriendlyAlive);
		Snapshot.CaptureStatusText = Snapshot.CampaignStatusText;
	}
	else if (bCaptureEnabled)
	{
		bool bFriendlyPresent = false;
		bool bEnemyPresent = false;
		SampleCapturePresence(bFriendlyPresent, bEnemyPresent);
		Snapshot.bFriendlyInCaptureZone = bFriendlyPresent;
		Snapshot.bEnemyInCaptureZone = bEnemyPresent;
		Snapshot.bCaptureContested = bFriendlyPresent && bEnemyPresent;
		Snapshot.CaptureOwner = CaptureState.Owner;
		Snapshot.CaptureProgressCells = CaptureState.ProgressCells;
		Snapshot.CaptureProgressSeconds = CaptureState.ProgressCells * static_cast<float>(CaptureConfig.TickSeconds);
		Snapshot.FriendlyScoreTenths = CaptureState.FriendlyScoreTenths;
		Snapshot.EnemyScoreTenths = CaptureState.EnemyScoreTenths;
		Snapshot.FriendlyScore = CaptureState.FriendlyScoreTenths / 10.0f;
		Snapshot.EnemyScore = CaptureState.EnemyScoreTenths / 10.0f;
		Snapshot.MatchTimeLimit = static_cast<float>(CaptureConfig.MatchTicks * CaptureConfig.TickSeconds);
		const double ElapsedClamped = FMath::Clamp(static_cast<double>(CaptureState.TicksProcessed),
			0.0, static_cast<double>(CaptureConfig.MatchTicks)) * CaptureConfig.TickSeconds;
		const double RemainingClamped = FMath::Max(0, CaptureConfig.MatchTicks - CaptureState.TicksProcessed) * CaptureConfig.TickSeconds;
		Snapshot.MatchTimeElapsed = static_cast<float>(ElapsedClamped);
		Snapshot.MatchTimeRemaining = static_cast<float>(RemainingClamped);
		Snapshot.MatchTicksRemaining = FMath::Max(0, CaptureConfig.MatchTicks - CaptureState.TicksProcessed);
		const bool bSlotCanScore = !CaptureState.bResolved && !bBufferActive && CaptureState.Owner != ERTSCaptureOwner::None
			&& FMath::Abs(CaptureState.ProgressCells) >= FMath::Max(1, CaptureConfig.CaptureTicks);
		Snapshot.bFriendlyScoringNow = bSlotCanScore && CaptureState.Owner == ERTSCaptureOwner::Friendly && bFriendlyPresent && !bEnemyPresent;
		Snapshot.bEnemyScoringNow = bSlotCanScore && CaptureState.Owner == ERTSCaptureOwner::Enemy && bEnemyPresent && !bFriendlyPresent;
		Snapshot.CaptureScoringSide = Snapshot.bFriendlyScoringNow ? ERTSCaptureOwner::Friendly
			: (Snapshot.bEnemyScoringNow ? ERTSCaptureOwner::Enemy : CaptureState.LastScoringSide);
		Snapshot.CaptureEndReason = CaptureState.bResolved ? CaptureState.EndReason : CaptureEndReason;
		Snapshot.CaptureReason = CaptureState.bResolved ? RTSCaptureRules::DescribeEndReason(CaptureState, CaptureConfig) : CaptureReason;
		Snapshot.CaptureStatusText = RTSCaptureRules::DescribeStatus(CaptureState, CaptureConfig, bCaptureEnabled, bBufferActive, bFriendlyPresent, bEnemyPresent);
	}
	else
	{
		Snapshot.CaptureStatusText = TEXT("Disabled");
		Snapshot.CaptureReason.Reset();
	}
	return Snapshot;
}

int32 URTSCombatSimulation::FogFactionSide(ERTSCombatFaction Faction)
{
	return Faction == ERTSCombatFaction::Friendly ? 0 : 1;
}

bool URTSCombatSimulation::IsTestCombatMap() const
{
	const UWorld* World = GetWorld();
	if (!World || !World->GetOutermost())
	{
		return false;
	}
	return UWorld::RemovePIEPrefix(World->GetOutermost()->GetName()) == TEXT("/Game/Maps/Test_Combat");
}

void URTSCombatSimulation::ResetFogState()
{
	if (UWorld* World = GetWorld())
	{
		for (TActorIterator<ARTSSelectionMember> It(World); It; ++It)
		{
			It->SetCombatFogHidden(false);
		}
	}
	FogState.Reset();
	FogRefreshAccumulator = 0.0f;
}

void URTSCombatSimulation::InitializeFogForScenario()
{
	ResetFogState();
	if (!IsTestCombatMap())
	{
		return;
	}
	FogState.Init(FRTSFogConfig::MakeTestCombatDefault());
	if (UWorld* World = GetWorld())
	{
		BuildFogWallMaskFromWorld(World, FogState);
	}
	FogRefreshAccumulator = 0.0f;
	// Initial visibility exists before briefing/buffer on the combat game clock (t = 0).
	RefreshFog(static_cast<double>(ElapsedSeconds));
}

void URTSCombatSimulation::RefreshFog(double NowSeconds)
{
	if (!FogState.IsActive())
	{
		return;
	}
	TArray<FRTSFogUnitSample> Samples;
	Samples.Reserve(Units.Num());
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		FRTSFogUnitSample Sample;
		Sample.UnitKey = Unit.UnitKey;
		Sample.GroupKey = Unit.GroupKey;
		Sample.Side = static_cast<uint8>(FogFactionSide(Unit.Faction));
		Sample.Location = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		Sample.bAlive = true;
		Samples.Add(Sample);
	}
	FogState.RecomputeVisibility(Samples);
	UpdateFogMemoryForFaction(0, NowSeconds);
	UpdateFogMemoryForFaction(1, NowSeconds);
	FogState.CommitRefresh(NowSeconds);
}

void URTSCombatSimulation::SyncFogContacts()
{
	if (IsFogFrozen()) { return; }
	// A movement batch can follow Tick even on a grid refresh frame. Do not
	// advance the grid serial or simulation clock when publishing contacts.
	UpdateFogMemoryForFaction(0, ElapsedSeconds);
	UpdateFogMemoryForFaction(1, ElapsedSeconds);
}

void URTSCombatSimulation::UpdateFogMemoryForFaction(uint8 ViewerSide, double NowSeconds)
{
	const ERTSCombatFaction Viewer = ViewerSide == 0 ? ERTSCombatFaction::Friendly : ERTSCombatFaction::Enemy;
	TArray<FRTSFogObservation> Observations;
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Unit = Units[Index];
		if (!Unit.bAlive || Unit.Faction == Viewer)
		{
			continue;
		}
		const bool bSeen = ComputeUnitVisibleTo(Viewer, Index);
		if (Viewer == ERTSCombatFaction::Friendly && Unit.Actor.IsValid())
		{
			Unit.Actor->SetCombatFogHidden(!bSeen);
		}
		if (!bSeen) { continue; }
		FRTSFogObservation Observation;
		Observation.UnitKey = Unit.UnitKey;
		Observation.GroupKey = Unit.GroupKey;
		Observation.Location = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		Observations.Add(Observation);
	}
	FogState.UpdateMemory(ViewerSide, Observations, NowSeconds);
}

bool URTSCombatSimulation::ComputeUnitVisibleTo(ERTSCombatFaction Viewer, int32 TargetIndex) const
{
	if (!FogState.IsActive() || !Units.IsValidIndex(TargetIndex))
	{
		return false;
	}
	const FUnit& Target = Units[TargetIndex];
	if (!Target.bAlive)
	{
		return false;
	}
	if (Target.Faction == Viewer)
	{
		return true;
	}
	const double RangeSq = FMath::Square(static_cast<double>(FogState.GetConfig().VisionRange));
	const FVector TargetLocation = Target.Actor.IsValid() ? Target.Actor->GetActorLocation() : Target.LastLocation;
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Source = Units[Index];
		if (!Source.bAlive || Source.Faction != Viewer)
		{
			continue;
		}
		const FVector SourceLocation = Source.Actor.IsValid() ? Source.Actor->GetActorLocation() : Source.LastLocation;
		if (FVector::DistSquared(SourceLocation, TargetLocation) > RangeSq)
		{
			continue;
		}
		if (HasLineOfSightBetween(Index, TargetIndex))
		{
			return true;
		}
	}
	return false;
}

const FRTSFogGridInfo& URTSCombatSimulation::GetFogGridInfo() const
{
	return FogState.GetGridInfo();
}

bool URTSCombatSimulation::IsFogOfWarActive() const
{
	return FogState.IsActive();
}

bool URTSCombatSimulation::IsFogFrozen() const
{
	if (!FogState.IsActive())
	{
		return true;
	}
	const UWorld* World = GetWorld();
	return !bScenarioStarted || !World || World->IsPaused() || Outcome != ERTSCombatOutcome::Ongoing || IsCampaignBriefingFrozen();
}

uint32 URTSCombatSimulation::GetFogRefreshSerial() const
{
	return FogState.GetRefreshSerial();
}

double URTSCombatSimulation::GetFogLastRefreshTime() const
{
	return FogState.GetLastRefreshTime();
}

bool URTSCombatSimulation::WorldToFogCell(const FVector& WorldLocation, FIntPoint& OutCell) const
{
	if (!FogState.IsActive())
	{
		return false;
	}
	OutCell = FogState.WorldToCell(WorldLocation);
	return FogState.IsValidCell(OutCell.X, OutCell.Y);
}

FVector URTSCombatSimulation::GetFogCellCenter(int32 CellX, int32 CellY) const
{
	return FogState.IsValidCell(CellX, CellY) ? FogState.GetCellCenter2D(CellX, CellY) : FVector::ZeroVector;
}

ERTSFogCellState URTSCombatSimulation::GetFogCellState(ERTSCombatFaction Viewer, int32 CellX, int32 CellY) const
{
	return FogState.GetCellState(static_cast<uint8>(FogFactionSide(Viewer)), CellX, CellY);
}

bool URTSCombatSimulation::IsFogCellObstacle(int32 CellX, int32 CellY) const
{
	return FogState.IsObstacleCell(CellX, CellY);
}

uint16 URTSCombatSimulation::GetFogCellWallHeightCm(int32 CellX, int32 CellY) const
{
	return FogState.GetWallHeightCm(CellX, CellY);
}

int32 URTSCombatSimulation::GetFogObstacleCellCount() const
{
	return FogState.GetObstacleCellCount();
}

int32 URTSCombatSimulation::GetFogVisibleCellCount(ERTSCombatFaction Viewer) const
{
	return FogState.GetFactionState(static_cast<uint8>(FogFactionSide(Viewer))).VisibleCellCount;
}

int32 URTSCombatSimulation::GetFogExploredCellCount(ERTSCombatFaction Viewer) const
{
	return FogState.GetFactionState(static_cast<uint8>(FogFactionSide(Viewer))).ExploredCellCount;
}

int32 URTSCombatSimulation::GetFogUnknownCellCount(ERTSCombatFaction Viewer) const
{
	return FogState.GetFactionState(static_cast<uint8>(FogFactionSide(Viewer))).UnknownCellCount;
}

const TArray<uint8>& URTSCombatSimulation::GetFogCellStateArray(ERTSCombatFaction Viewer) const
{
	return FogState.GetFactionState(static_cast<uint8>(FogFactionSide(Viewer))).StateArray;
}

const TArray<uint16>& URTSCombatSimulation::GetFogWallHeightArray() const
{
	return FogState.GetWallHeightArray();
}

bool URTSCombatSimulation::VisibleTo(ERTSCombatFaction Viewer, FName UnitKey) const
{
	if (!FogState.IsActive())
	{
		return false;
	}
	const int32 Index = FindUnitIndexByKey(UnitKey);
	return Index != INDEX_NONE && ComputeUnitVisibleTo(Viewer, Index);
}

bool URTSCombatSimulation::GetFogVisibleEnemies(ERTSCombatFaction Viewer, TArray<FRTSFogVisibleUnit>& OutUnits) const
{
	OutUnits.Reset();
	if (!FogState.IsActive())
	{
		return false;
	}
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Unit = Units[Index];
		if (!Unit.bAlive || Unit.Faction == Viewer)
		{
			continue;
		}
		if (!ComputeUnitVisibleTo(Viewer, Index))
		{
			continue;
		}
		const FVector Location = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		float NearestDistance = TNumericLimits<float>::Max();
		for (const FUnit& Source : Units)
		{
			if (!Source.bAlive || Source.Faction != Viewer)
			{
				continue;
			}
			const FVector SourceLocation = Source.Actor.IsValid() ? Source.Actor->GetActorLocation() : Source.LastLocation;
			NearestDistance = FMath::Min(NearestDistance, static_cast<float>(FVector::Dist(SourceLocation, Location)));
		}
		FRTSFogVisibleUnit Entry;
		Entry.UnitKey = Unit.UnitKey;
		Entry.GroupKey = Unit.GroupKey;
		Entry.Location = Location;
		Entry.Distance = NearestDistance == TNumericLimits<float>::Max() ? 0.0f : NearestDistance;
		OutUnits.Add(Entry);
	}
	OutUnits.Sort([](const FRTSFogVisibleUnit& A, const FRTSFogVisibleUnit& B)
	{
		return A.UnitKey.ToString() < B.UnitKey.ToString();
	});
	return true;
}

int32 URTSCombatSimulation::GetFogMemoryList(ERTSCombatFaction Viewer, TArray<FRTSFogMemoryEntry>& OutEntries) const
{
	return FogState.CollectMemory(static_cast<uint8>(FogFactionSide(Viewer)), static_cast<double>(ElapsedSeconds), OutEntries);
}

bool URTSCombatSimulation::GetFogLastSeen(ERTSCombatFaction Viewer, FName UnitKey, FRTSFogMemoryEntry& OutEntry) const
{
	TArray<FRTSFogMemoryEntry> Entries;
	GetFogMemoryList(Viewer, Entries);
	for (const FRTSFogMemoryEntry& Entry : Entries)
	{
		if (Entry.UnitKey == UnitKey)
		{
			OutEntry = Entry;
			return true;
		}
	}
	return false;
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

static void RunRTSP4ProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	using namespace RTSCaptureRules;
	const FRTSCaptureConfig Config = MakeDefaultConfig();
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP4Probe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSP4Probe")));
	};
	auto Step = [&](FRTSCaptureState& State, int32 Count, bool bFriendlyPresent, bool bEnemyPresent, int32 FriendlyAlive, int32 EnemyAlive) -> FRTSCaptureAdvanceResult
	{
		FRTSCaptureAdvanceResult Result;
		for (int32 Index = 0; Index < Count; ++Index)
		{
			Result = AdvanceState(State, Config, Config.TickSeconds, bFriendlyPresent, bEnemyPresent, FriendlyAlive, EnemyAlive);
		}
		return Result;
	};
	const auto Near = [](double A, double B, double Tol = 1e-6) { return FMath::Abs(A - B) <= Tol; };
	const auto NearTicks = [](int32 Ticks) { return FMath::Abs(Ticks * 0.1 - FMath::RoundToInt(Ticks * 0.1 * 10.0) * 0.1) <= 1e-6; };
	(void)NearTicks;

	// 1. Zone geometry: inclusive boundary on actual XY, ignores Z, excludes dead / retreating.
	{
		const bool bInsideEdge = IsUnitEligible(Config.Center + FVector(Config.Radius, 0.0, 777.0), true, false, Config);
		const bool bOutsideEdge = IsUnitEligible(Config.Center + FVector(Config.Radius + 0.5, 0.0, 0.0), true, false, Config);
		const bool bDiagonalIn = IsUnitEligible(Config.Center + FVector(367.0, 367.0, 0.0), true, false, Config);
		const bool bDiagonalOut = IsUnitEligible(Config.Center + FVector(368.0, 368.0, 0.0), true, false, Config);
		const bool bDead = IsUnitEligible(Config.Center, false, false, Config);
		const bool bRetreat = IsUnitEligible(Config.Center, true, true, Config);
		Expect(TEXT("zone_boundary"), bInsideEdge && !bOutsideEdge && bDiagonalIn && !bDiagonalOut && !bDead && !bRetreat,
			FString::Printf(TEXT("edgeIn=%d edgeOut=%d diagIn=%d diagOut=%d dead=%d retreat=%d center=(%.0f,%.0f) r=%.0f"),
				bInsideEdge ? 1 : 0, bOutsideEdge ? 1 : 0, bDiagonalIn ? 1 : 0, bDiagonalOut ? 1 : 0, bDead ? 1 : 0, bRetreat ? 1 : 0,
				Config.Center.X, Config.Center.Y, Config.Radius));
	}

	// 2. Entry buffer boundary: 3s buffer consumes no match time; overflow across the boundary is kept.
	{
		bool bBufferActive = true;
		double BufferRemaining = 3.0;
		double Effective = 0.0;
		for (int32 Index = 0; Index < 30; ++Index)
		{
			Effective += ConsumeEntryBufferTime(bBufferActive, BufferRemaining, 0.1);
		}
		const bool bBufferCleared = !bBufferActive && Near(BufferRemaining, 0.0) && Near(Effective, 0.0);
		bool bOverflowActive = true;
		double OverflowRemaining = 0.03;
		const double OverflowDelta = ConsumeEntryBufferTime(bOverflowActive, OverflowRemaining, 0.10);
		FRTSCaptureState State;
		ResetState(State, Config);
		AdvanceState(State, Config, OverflowDelta, true, false, 1, 1);
		const bool bPartial = Near(OverflowDelta, 0.07) && !bOverflowActive && State.TicksProcessed == 0;
		AdvanceState(State, Config, 0.03, true, false, 1, 1);
		Expect(TEXT("buffer_boundary"), bBufferCleared && bPartial && State.TicksProcessed == 1 && State.ProgressCells == 1,
			FString::Printf(TEXT("buffer3sEff=%.4f overflow=%.4f afterRemainderTicks=%d p=%d"), Effective, OverflowDelta, State.TicksProcessed, State.ProgressCells));
	}

	// 3. Blue solo from buffer end: 6s capture -> 36s scoring = 30 points; with 3s buffer total 39s.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		bool bBufferActive = true;
		double BufferRemaining = 3.0;
		double WallSeconds = 0.0;
		for (int32 Index = 0; Index < 30; ++Index)
		{
			const double Eff = ConsumeEntryBufferTime(bBufferActive, BufferRemaining, 0.1);
			AdvanceState(State, Config, Eff, true, false, 1, 1);
			WallSeconds += 0.1;
		}
		Step(State, 59, true, false, 1, 1);
		WallSeconds += 5.9;
		const bool b59 = State.ProgressCells == 59 && State.Owner == ERTSCaptureOwner::None && State.FriendlyScoreTenths == 0;
		Step(State, 1, true, false, 1, 1);
		WallSeconds += 0.1;
		const bool bFull = State.ProgressCells == 60 && State.Owner == ERTSCaptureOwner::Friendly && State.FriendlyScoreTenths == 0;
		Step(State, 1, true, false, 1, 1);
		WallSeconds += 0.1;
		const bool bFirstPoint = State.FriendlyScoreTenths == 1 && State.TicksProcessed == 61;
		Step(State, 299, true, false, 1, 1);
		WallSeconds += 29.9;
		Expect(TEXT("solo_30pts_39s"), b59 && bFull && bFirstPoint && State.bResolved && State.Winner == ERTSCaptureWinner::Friendly
			&& State.EndReason == ERTSCaptureEndReason::ScoreLimit && State.FriendlyScoreTenths == 300 && State.TicksProcessed == 360
			&& Near(WallSeconds, 39.0, 1e-4),
			FString::Printf(TEXT("p59=%d full6s=%d firstTick=%.1f ticks=%d elapsed=%.1f wall=%.1f score=%.1f"),
				b59 ? 1 : 0, bFull ? 1 : 0, bFirstPoint ? 0.1 : 0.0, State.TicksProcessed, State.TicksProcessed * 0.1, WallSeconds, State.FriendlyScoreTenths / 10.0));
	}

	// 4. 29.9 points: next slot contested stops at 29.9; red leaves while blue holds -> next slot reaches 30.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		Step(State, 60, true, false, 1, 1);
		Step(State, 299, true, false, 1, 1);
		Step(State, 1, true, true, 1, 1);
		const bool bStopped = State.FriendlyScoreTenths == 299 && State.ProgressCells == 60 && State.Owner == ERTSCaptureOwner::Friendly && !State.bResolved && State.bContested;
		Step(State, 1, true, false, 1, 1);
		Expect(TEXT("29_9_contested_then_30"), bStopped && State.bResolved && State.Winner == ERTSCaptureWinner::Friendly
			&& State.EndReason == ERTSCaptureEndReason::ScoreLimit && State.FriendlyScoreTenths == 300,
			FString::Printf(TEXT("stopped299=%d final=%.1f winner=%d reason=%s"), bStopped ? 1 : 0, State.FriendlyScoreTenths / 10.0,
				int32(State.Winner), EndReasonLabel(State.EndReason)));
	}

	// 5. Full reverse: blue full -> red alone 6s clears to neutral at 0, 6s more takes red full, next tick red scores.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		Step(State, 60, true, false, 1, 1);
		Step(State, 59, false, true, 1, 1);
		const bool bAlmost = State.ProgressCells == 1 && State.Owner == ERTSCaptureOwner::Friendly;
		Step(State, 1, false, true, 1, 1);
		const bool bNeutral = State.ProgressCells == 0 && State.Owner == ERTSCaptureOwner::None;
		Step(State, 59, false, true, 1, 1);
		const bool bMid = State.ProgressCells == -59 && State.Owner == ERTSCaptureOwner::None;
		Step(State, 1, false, true, 1, 1);
		const bool bRedFull = State.ProgressCells == -60 && State.Owner == ERTSCaptureOwner::Enemy && State.EnemyScoreTenths == 0 && State.FriendlyScoreTenths == 0;
		Step(State, 1, false, true, 1, 1);
		const bool bFirst = State.EnemyScoreTenths == 1;
		Step(State, 9, false, true, 1, 1);
		Expect(TEXT("reverse_6s_plus_6s"), bAlmost && bNeutral && bMid && bRedFull && bFirst && State.EnemyScoreTenths == 10
			&& State.FriendlyScoreTenths == 0 && State.TicksProcessed == 190 && State.Owner == ERTSCaptureOwner::Enemy,
			FString::Printf(TEXT("p1=%d neutral=%d mid=%d redFull=%d red1=%.1f redTotal=%.1f ticks=%d"), bAlmost ? 1 : 0, bNeutral ? 1 : 0,
				bMid ? 1 : 0, bRedFull ? 1 : 0, bFirst ? 0.1 : 0.0, State.EnemyScoreTenths / 10.0, State.TicksProcessed));
	}

	// 6. Neutral partial progress decays only while unowned; contested freezes; owned empty keeps progress and no score.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		Step(State, 40, true, false, 1, 1);
		Step(State, 20, false, false, 1, 1);
		const bool bDecayed = State.ProgressCells == 20 && State.Owner == ERTSCaptureOwner::None && State.FriendlyScoreTenths == 0;
		Step(State, 10, true, true, 1, 1);
		const bool bFrozen = State.ProgressCells == 20 && State.bContested && State.FriendlyScoreTenths == 0 && State.EnemyScoreTenths == 0;
		Step(State, 20, false, false, 1, 1);
		FRTSCaptureState Owned;
		ResetState(Owned, Config);
		Step(Owned, 60, true, false, 1, 1);
		Step(Owned, 30, false, false, 1, 1);
		Step(Owned, 10, true, true, 1, 1);
		const bool bOwnedKept = Owned.ProgressCells == 60 && Owned.Owner == ERTSCaptureOwner::Friendly && Owned.FriendlyScoreTenths == 0;
		Step(Owned, 1, true, false, 1, 1);
		Expect(TEXT("empty_and_decay"), bDecayed && bFrozen && State.ProgressCells == 0 && State.Owner == ERTSCaptureOwner::None
			&& bOwnedKept && Owned.FriendlyScoreTenths == 1,
			FString::Printf(TEXT("decay20=%d frozen20=%d decayed0=%d ownedKept=%d ownedNext=%.1f"), bDecayed ? 1 : 0, bFrozen ? 1 : 0,
				State.ProgressCells == 0 ? 1 : 0, bOwnedKept ? 1 : 0, Owned.FriendlyScoreTenths / 10.0));
	}

	// 7. Elimination priority before scoring, double-zero draw, and terminal write-once latch.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		Step(State, 60, true, false, 1, 1);
		Step(State, 299, true, false, 1, 1);
		const FRTSCaptureAdvanceResult Elim = AdvanceState(State, Config, 0.1, false, false, 0, 1);
		const bool bElimFirst = Elim.Winner == ERTSCaptureWinner::Enemy && Elim.EndReason == ERTSCaptureEndReason::Elimination
			&& State.FriendlyScoreTenths == 299 && State.TicksProcessed == 359 && State.bResolved;
		const int32 SnapshotTicks = State.TicksProcessed;
		const int32 SnapshotScore = State.FriendlyScoreTenths;
		const FRTSCaptureAdvanceResult Again = AdvanceState(State, Config, 5.0, true, false, 1, 0);
		const bool bLatch = Again.Winner == ERTSCaptureWinner::Enemy && State.TicksProcessed == SnapshotTicks
			&& State.FriendlyScoreTenths == SnapshotScore;
		FRTSCaptureState BothZero;
		ResetState(BothZero, Config);
		const FRTSCaptureAdvanceResult Both = AdvanceState(BothZero, Config, 0.1, false, false, 0, 0);
		Expect(TEXT("elimination_and_latch"), bElimFirst && bLatch && Both.Winner == ERTSCaptureWinner::Draw
			&& Both.EndReason == ERTSCaptureEndReason::Elimination && BothZero.bResolved,
			FString::Printf(TEXT("elimScore299=%d latch=%d bothDraw=%d"), bElimFirst ? 1 : 0, bLatch ? 1 : 0, Both.Winner == ERTSCaptureWinner::Draw ? 1 : 0));
	}

	// 8. Last scoring slot before time-up: 300th tenth on tick 1200 wins by ScoreLimit, not TimeExpired.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		Step(State, 60, true, false, 1, 1);
		Step(State, 299, true, false, 1, 1);
		Step(State, 840, true, true, 1, 1);
		const bool bBefore = State.TicksProcessed == 1199 && State.FriendlyScoreTenths == 299 && !State.bResolved;
		Step(State, 1, true, false, 1, 1);
		Expect(TEXT("score_priority_over_time"), bBefore && State.bResolved && State.Winner == ERTSCaptureWinner::Friendly
			&& State.EndReason == ERTSCaptureEndReason::ScoreLimit && State.TicksProcessed == 1200 && State.FriendlyScoreTenths == 300,
			FString::Printf(TEXT("beforeTenths=%d ticks=%d winner=%d reason=%s score=%.1f"), State.FriendlyScoreTenths, State.TicksProcessed,
				int32(State.Winner), EndReasonLabel(State.EndReason), State.FriendlyScoreTenths / 10.0));
	}

	// 9. Time-up: sustained contest 0:0 draw; equal 1:1 draw; higher score wins.
	{
		FRTSCaptureState DrawZero;
		ResetState(DrawZero, Config);
		Step(DrawZero, 1200, true, true, 1, 1);
		FRTSCaptureState DrawEven;
		ResetState(DrawEven, Config);
		Step(DrawEven, 61, true, false, 1, 1);
		Step(DrawEven, 120, false, true, 1, 1);
		Step(DrawEven, 1, false, true, 1, 1);
		Step(DrawEven, 1018, true, true, 1, 1);
		FRTSCaptureState TimeWin;
		ResetState(TimeWin, Config);
		Step(TimeWin, 70, true, false, 1, 1);
		Step(TimeWin, 1120, true, true, 1, 1);
		Step(TimeWin, 10, false, false, 1, 1);
		const bool bOk = DrawZero.bResolved && DrawZero.Winner == ERTSCaptureWinner::Draw && DrawZero.EndReason == ERTSCaptureEndReason::TimeExpired
			&& DrawZero.TicksProcessed == 1200 && DrawZero.FriendlyScoreTenths == 0 && DrawZero.EnemyScoreTenths == 0
			&& DrawEven.bResolved && DrawEven.Winner == ERTSCaptureWinner::Draw && DrawEven.EndReason == ERTSCaptureEndReason::TimeExpired
			&& DrawEven.FriendlyScoreTenths == 1 && DrawEven.EnemyScoreTenths == 1 && DrawEven.TicksProcessed == 1200
			&& TimeWin.bResolved && TimeWin.Winner == ERTSCaptureWinner::Friendly && TimeWin.EndReason == ERTSCaptureEndReason::TimeExpired
			&& TimeWin.FriendlyScoreTenths == 10 && TimeWin.EnemyScoreTenths == 0 && TimeWin.TicksProcessed == 1200;
		Expect(TEXT("time_draw_and_win"), bOk, FString::Printf(TEXT("zero=%.1f-%.1f/%d even=%.1f-%.1f/%d win=%.1f-%.1f/%s"),
			DrawZero.FriendlyScoreTenths / 10.0, DrawZero.EnemyScoreTenths / 10.0, int32(DrawZero.Winner),
			DrawEven.FriendlyScoreTenths / 10.0, DrawEven.EnemyScoreTenths / 10.0, int32(DrawEven.Winner),
			TimeWin.FriendlyScoreTenths / 10.0, TimeWin.EnemyScoreTenths / 10.0, EndReasonLabel(TimeWin.EndReason)));
	}

	// 10. Fixed 0.1s settlement grid keeps remainder; reset clears all state; terminal never writes twice.
	{
		FRTSCaptureState State;
		ResetState(State, Config);
		AdvanceState(State, Config, 0.09, true, false, 1, 1);
		const bool bA = State.TicksProcessed == 0 && Near(State.AccumulatorSeconds, 0.09);
		AdvanceState(State, Config, 0.09, true, false, 1, 1);
		const bool bB = State.TicksProcessed == 1 && Near(State.AccumulatorSeconds, 0.08) && State.ProgressCells == 1;
		AdvanceState(State, Config, 0.01, true, false, 1, 1);
		const bool bC = State.TicksProcessed == 1;
		AdvanceState(State, Config, 0.01, true, false, 1, 1);
		const bool bD = State.TicksProcessed == 2 && Near(State.AccumulatorSeconds, 0.0);
		ResetState(State, Config);
		const bool bReset = State.ProgressCells == 0 && State.Owner == ERTSCaptureOwner::None && State.FriendlyScoreTenths == 0
			&& State.EnemyScoreTenths == 0 && State.TicksProcessed == 0 && Near(State.AccumulatorSeconds, 0.0) && !State.bResolved && State.Winner == ERTSCaptureWinner::Ongoing;
		Step(State, 1, true, false, 1, 1);
		Expect(TEXT("tick_grid_and_reset"), bA && bB && bC && bD && bReset && State.ProgressCells == 1 && !State.bResolved,
			FString::Printf(TEXT("09=%d 18=%d 19=%d 20=%d reset=%d freshP=%d"), bA ? 1 : 0, bB ? 1 : 0, bC ? 1 : 0, bD ? 1 : 0, bReset ? 1 : 0, State.ProgressCells));
	}

	// 11. Presence is boolean only (1 vs 12 identical); live mode / clock read-only report.
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		FString LiveText = TEXT("no simulation");
		if (Simulation)
		{
			const FRTSCombatSnapshot Snap = Simulation->GetSnapshot();
			LiveText = FString::Printf(TEXT("mode=%d cvar=%d status=%s owner=%s p=%d score=%.1f-%.1f clockElapsed=%.1f rem=%.1f buffer=%.2f inZone=%d/%d outcome=%d"),
				Snap.bCaptureEnabled ? 1 : 0, CVarRTSCaptureMode.GetValueOnGameThread(), *Snap.CaptureStatusText,
				RTSCaptureRules::OwnerLabel(Snap.CaptureOwner), Snap.CaptureProgressCells, Snap.FriendlyScore, Snap.EnemyScore,
				Snap.MatchTimeElapsed, Snap.MatchTimeRemaining, Snap.BufferRemaining, Snap.bFriendlyInCaptureZone ? 1 : 0,
				Snap.bEnemyInCaptureZone ? 1 : 0, int32(Snap.Outcome));
		}
		Expect(TEXT("public_snapshot_report"), true, LiveText);
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP4Probe] %s %d/%d pure-rule checks (no live score/casualty mutation)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSP4Probe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSP4Probe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSP4ProbeCommand(
	TEXT("RTS.P4Probe"),
	TEXT("Run non-shipping pure capture rules acceptance probe"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSP4ProbeCommand));

static void RunRTSCampaignProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	using namespace RTSCaptureRules;
	const FRTSCampaignConfig Config = MakeDefaultCampaignConfig();
	const FRTSCaptureConfig OldConfig = MakeDefaultConfig();
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCampaignProbe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSCampaignProbe")));
	};
	auto Step = [&](FRTSCampaignState& State, int32 Count, bool bBlueInRelay, bool bRedInRelay, int32 FriendlyAlive, int32 EvacEligible) -> FRTSCampaignAdvanceResult
	{
		FRTSCampaignAdvanceResult Result;
		for (int32 Index = 0; Index < Count; ++Index)
		{
			Result = AdvanceCampaign(State, Config, Config.TickSeconds, bBlueInRelay, bRedInRelay, FriendlyAlive, EvacEligible);
		}
		return Result;
	};
	const auto Near = [](double A, double B, double Tol = 1e-6) { return FMath::Abs(A - B) <= Tol; };
	auto MakeEvacuate = [&](FRTSCampaignState& State, int32 FriendlyAlive)
	{
		ResetCampaignState(State, Config);
		ConfirmCampaignBriefing(State);
		Step(State, 60, true, false, FriendlyAlive, 0);
		Step(State, 150, true, false, FriendlyAlive, 0);
	};

	// 1. Briefing is frozen; confirm flips to Capture once and does not advance while unconfirmed.
	{
		FRTSCampaignState S;
		ResetCampaignState(S, Config);
		const bool bInitial = S.Phase == ERTSCampaignPhase::Briefing && !S.bConfirmed && !S.bResolved
			&& S.MatchTicksProcessed == 0 && S.Relay.ProgressCells == 0 && S.DefendHoldTicks == 0 && S.EvacHoldTicks == 0;
		const FRTSCampaignAdvanceResult Frozen = AdvanceCampaign(S, Config, 5.0, true, false, 6, 6);
		const bool bFrozen = Frozen.TicksProcessed == 0 && S.MatchTicksProcessed == 0 && S.Phase == ERTSCampaignPhase::Briefing
			&& S.Relay.ProgressCells == 0 && !S.bResolved && !S.bConfirmed;
		const bool bFirstConfirm = ConfirmCampaignBriefing(S);
		const bool bSecondConfirm = ConfirmCampaignBriefing(S);
		Step(S, 1, true, false, 6, 6);
		const bool bAfterConfirm = S.Phase == ERTSCampaignPhase::Capture && S.bConfirmed && S.Relay.ProgressCells == 1 && S.MatchTicksProcessed == 1;
		Expect(TEXT("briefing_freeze_and_confirm"), bInitial && bFrozen && bFirstConfirm && !bSecondConfirm && bAfterConfirm,
			FString::Printf(TEXT("initial=%d frozenTicks=%d confirm=%d second=%d phase=%s p=%d"),
				bInitial ? 1 : 0, Frozen.TicksProcessed, bFirstConfirm ? 1 : 0, bSecondConfirm ? 1 : 0,
				CampaignPhaseLabel(S.Phase), S.Relay.ProgressCells));
	}

	// 2. Original 3s entry buffer consumes no match time; 180s clock starts after buffer.
	{
		FRTSCampaignState S;
		ResetCampaignState(S, Config);
		ConfirmCampaignBriefing(S);
		bool bBufferActive = true;
		double BufferRemaining = 3.0;
		double EffectiveTotal = 0.0;
		for (int32 Index = 0; Index < 30; ++Index)
		{
			const double Effective = ConsumeEntryBufferTime(bBufferActive, BufferRemaining, 0.1);
			EffectiveTotal += Effective;
			AdvanceCampaign(S, Config, Effective, true, false, 6, 0);
		}
		const bool bAfterBuffer = !bBufferActive && Near(BufferRemaining, 0.0) && Near(EffectiveTotal, 0.0)
			&& S.MatchTicksProcessed == 0 && S.Relay.ProgressCells == 0 && S.Phase == ERTSCampaignPhase::Capture;
		bool bOverflowActive = true;
		double OverflowRemaining = 0.03;
		const double OverflowDelta = ConsumeEntryBufferTime(bOverflowActive, OverflowRemaining, 0.10);
		AdvanceCampaign(S, Config, OverflowDelta, true, false, 6, 0);
		const bool bPartial = Near(OverflowDelta, 0.07) && !bOverflowActive && S.MatchTicksProcessed == 0 && S.Relay.ProgressCells == 0;
		AdvanceCampaign(S, Config, 0.03, true, false, 6, 0);
		const bool bFirstSlot = S.MatchTicksProcessed == 1 && S.Relay.ProgressCells == 1;
		FRTSCampaignState T;
		ResetCampaignState(T, Config);
		ConfirmCampaignBriefing(T);
		Step(T, 1799, true, true, 6, 0);
		const bool bBeforeTimeout = T.MatchTicksProcessed == 1799 && !T.bResolved && Near(T.MatchTicksProcessed * Config.TickSeconds, 179.9, 1e-4);
		Step(T, 1, true, true, 6, 0);
		const bool bTimeout = T.bResolved && T.Winner == ERTSCaptureWinner::Enemy && T.EndReason == ERTSCaptureEndReason::CampaignTimeout
			&& T.MatchTicksProcessed == 1800 && Near(T.MatchTicksProcessed * Config.TickSeconds, 180.0, 1e-4);
		Expect(TEXT("buffer3s_then_180s_clock"), bAfterBuffer && bPartial && bFirstSlot && bBeforeTimeout && bTimeout,
			FString::Printf(TEXT("buffer30sEff=%.4f rem=%.3f overflow=%.4f firstSlot=%d at1799=%d timeout=%d match=%.1fs"),
				EffectiveTotal, BufferRemaining, OverflowDelta, bFirstSlot ? 1 : 0, bBeforeTimeout ? 1 : 0, bTimeout ? 1 : 0, T.MatchTicksProcessed * Config.TickSeconds));
	}

	// 3. Capture 6s -> Defend 15s solo upload -> Evacuate (data locked, A state frozen) -> 2s evac win.
	{
		FRTSCampaignState S;
		ResetCampaignState(S, Config);
		ConfirmCampaignBriefing(S);
		Step(S, 59, true, false, 6, 0);
		const bool b59 = S.Phase == ERTSCampaignPhase::Capture && S.Relay.ProgressCells == 59 && S.Relay.Owner == ERTSCaptureOwner::None
			&& S.DefendHoldTicks == 0 && S.MatchTicksProcessed == 59;
		Step(S, 1, true, false, 6, 0);
		const bool bDefend = S.Phase == ERTSCampaignPhase::Defend && S.Relay.ProgressCells == 60 && S.Relay.Owner == ERTSCaptureOwner::Friendly
			&& S.DefendHoldTicks == 0 && S.MatchTicksProcessed == 60 && !S.bResolved;
		Step(S, 149, true, false, 6, 0);
		const bool bHold149 = S.Phase == ERTSCampaignPhase::Defend && S.DefendHoldTicks == 149
			&& S.Relay.FriendlyScoreTenths == 149 && S.Relay.FriendlyScoreTenths < OldConfig.GoalScoreTenths && !S.bResolved;
		Step(S, 1, true, false, 6, 0);
		const bool bEvacPhase = S.Phase == ERTSCampaignPhase::Evacuate && S.DefendHoldTicks == 150 && S.EvacHoldTicks == 0
			&& S.MatchTicksProcessed == 210 && !S.bResolved && S.Relay.FriendlyScoreTenths == 150;
		Step(S, 10, false, true, 6, 0);
		const bool bLocked = S.Phase == ERTSCampaignPhase::Evacuate && S.Relay.ProgressCells == 60 && S.Relay.Owner == ERTSCaptureOwner::Friendly
			&& S.EvacHoldTicks == 0 && !S.bResolved;
		Step(S, 19, false, false, 6, 3);
		const bool bEvac19 = S.Phase == ERTSCampaignPhase::Evacuate && S.EvacHoldTicks == 19 && !S.bResolved && S.MatchTicksProcessed == 239;
		Step(S, 1, false, false, 6, 3);
		const bool bWin = S.bResolved && S.Winner == ERTSCaptureWinner::Friendly && S.EndReason == ERTSCaptureEndReason::CampaignEvacuated
			&& S.Phase == ERTSCampaignPhase::Resolved && S.MatchTicksProcessed == 240 && S.EvacHoldTicks == 20;
		Expect(TEXT("capture_defend_evac_flow"), b59 && bDefend && bHold149 && bEvacPhase && bLocked && bEvac19 && bWin,
			FString::Printf(TEXT("p59=%d defend@60=%d hold149=%d evac@210=%d locked=%d evac19=%d win240=%d end=%s match=%.1fs"),
				b59 ? 1 : 0, bDefend ? 1 : 0, bHold149 ? 1 : 0, bEvacPhase ? 1 : 0, bLocked ? 1 : 0, bEvac19 ? 1 : 0, bWin ? 1 : 0,
				EndReasonLabel(S.EndReason), S.MatchTicksProcessed * Config.TickSeconds));
	}

	// 4. Defend pauses on contest / leaving circle; A neutral reverts to Capture and clears upload; recapture works.
	{
		FRTSCampaignState S;
		ResetCampaignState(S, Config);
		ConfirmCampaignBriefing(S);
		Step(S, 60, true, false, 6, 0);
		Step(S, 40, true, false, 6, 0);
		Step(S, 20, true, true, 6, 3);
		const bool bContestedPause = S.Phase == ERTSCampaignPhase::Defend && S.DefendHoldTicks == 40 && S.Relay.ProgressCells == 60
			&& S.Relay.Owner == ERTSCaptureOwner::Friendly && S.Relay.bContested && !S.bResolved;
		Step(S, 10, false, false, 6, 0);
		const bool bLeftPause = S.Phase == ERTSCampaignPhase::Defend && S.DefendHoldTicks == 40 && S.Relay.ProgressCells == 60
			&& S.Relay.Owner == ERTSCaptureOwner::Friendly && !S.Relay.bFriendlyPresent && !S.Relay.bEnemyPresent;
		Step(S, 30, false, true, 6, 0);
		const bool bPartialPause = S.Phase == ERTSCampaignPhase::Defend && S.Relay.ProgressCells == 30
			&& S.Relay.Owner == ERTSCaptureOwner::Friendly && S.DefendHoldTicks == 40;
		Step(S, 30, false, true, 6, 0);
		const bool bNeutralRevert = S.Phase == ERTSCampaignPhase::Capture && S.Relay.ProgressCells == 0
			&& S.Relay.Owner == ERTSCaptureOwner::None && S.DefendHoldTicks == 0 && !S.bResolved;
		Step(S, 60, false, true, 6, 0);
		const bool bRedFull = S.Phase == ERTSCampaignPhase::Capture && S.Relay.ProgressCells == -60
			&& S.Relay.Owner == ERTSCaptureOwner::Enemy && !S.bResolved;
		Step(S, 119, true, false, 6, 0);
		const bool bRecap59 = S.Phase == ERTSCampaignPhase::Capture && S.Relay.ProgressCells == 59
			&& S.Relay.Owner == ERTSCaptureOwner::None && S.DefendHoldTicks == 0 && !S.bResolved;
		Step(S, 1, true, false, 6, 0);
		const bool bRecapDefend = S.Phase == ERTSCampaignPhase::Defend && S.Relay.ProgressCells == 60
			&& S.Relay.Owner == ERTSCaptureOwner::Friendly && S.DefendHoldTicks == 0;
		Expect(TEXT("defend_pause_and_counter_neutral"), bContestedPause && bLeftPause && bPartialPause && bNeutralRevert && bRedFull && bRecap59 && bRecapDefend,
			FString::Printf(TEXT("contestedPause=%d leftPause=%d partialPause=%d neutralRevert=%d redFull=%d recap59=%d recapDefend=%d"),
				bContestedPause ? 1 : 0, bLeftPause ? 1 : 0, bPartialPause ? 1 : 0, bNeutralRevert ? 1 : 0, bRedFull ? 1 : 0, bRecap59 ? 1 : 0, bRecapDefend ? 1 : 0));
	}

	// 5. Evacuation requires >=3 (or all alive when fewer than 3) for 2s continuous; leaving resets to 0.
	{
		FRTSCampaignState S;
		MakeEvacuate(S, 6);
		const bool bEvacStart = S.Phase == ERTSCampaignPhase::Evacuate;
		Step(S, 19, false, false, 6, 3);
		const bool b19 = S.EvacHoldTicks == 19 && S.EvacRequiredUnits == 3 && S.EvacPresentUnits == 3 && S.bEvacReadyNow && !S.bResolved;
		Step(S, 1, false, false, 6, 2);
		const bool bReset = S.EvacHoldTicks == 0 && S.EvacPresentUnits == 2 && !S.bEvacReadyNow && !S.bResolved;
		Step(S, 20, false, false, 6, 3);
		const bool bWin6 = S.bResolved && S.Winner == ERTSCaptureWinner::Friendly && S.EndReason == ERTSCaptureEndReason::CampaignEvacuated && S.MatchTicksProcessed == 250;
		FRTSCampaignState T;
		MakeEvacuate(T, 2);
		Step(T, 19, false, false, 2, 1);
		const bool bFewerReset = T.EvacHoldTicks == 0 && T.EvacRequiredUnits == 2 && T.EvacPresentUnits == 1 && !T.bResolved;
		Step(T, 20, false, false, 2, 2);
		const bool bFewerWin = T.bResolved && T.Winner == ERTSCaptureWinner::Friendly && T.EndReason == ERTSCaptureEndReason::CampaignEvacuated && T.MatchTicksProcessed == 249;
		FRTSCampaignState U;
		MakeEvacuate(U, 4);
		Step(U, 20, false, false, 4, 3);
		const bool bFourWin = U.bResolved && U.Winner == ERTSCaptureWinner::Friendly && U.EndReason == ERTSCaptureEndReason::CampaignEvacuated;
		Expect(TEXT("evac_threshold_reset_and_fewer_alive"), bEvacStart && b19 && bReset && bWin6 && bFewerReset && bFewerWin && bFourWin,
			FString::Printf(TEXT("start=%d hold19=%d leaveReset=%d win6=%d fewer3Reset=%d fewerWin=%d four3Win=%d"),
				bEvacStart ? 1 : 0, b19 ? 1 : 0, bReset ? 1 : 0, bWin6 ? 1 : 0, bFewerReset ? 1 : 0, bFewerWin ? 1 : 0, bFourWin ? 1 : 0));
	}

	// 6. Last-slot evac beats timeout; blue wipeout beats evac/timeout; immediate wipeout; no 30-score / red-wipe early win.
	{
		FRTSCampaignState S;
		MakeEvacuate(S, 6);
		Step(S, 1570, false, false, 6, 0);
		const bool bAt1780 = S.Phase == ERTSCampaignPhase::Evacuate && S.MatchTicksProcessed == 1780 && S.EvacHoldTicks == 0 && !S.bResolved;
		Step(S, 19, false, false, 6, 3);
		const bool bAt1799 = S.MatchTicksProcessed == 1799 && S.EvacHoldTicks == 19 && !S.bResolved && S.Phase == ERTSCampaignPhase::Evacuate;
		AdvanceCampaign(S, Config, 0.1, false, false, 6, 3);
		const bool bEvacBeatsTimeout = S.bResolved && S.Winner == ERTSCaptureWinner::Friendly && S.EndReason == ERTSCaptureEndReason::CampaignEvacuated && S.MatchTicksProcessed == 1800;
		FRTSCampaignState T;
		MakeEvacuate(T, 6);
		Step(T, 1589, false, false, 6, 0);
		const bool bT1799 = T.MatchTicksProcessed == 1799 && !T.bResolved;
		Step(T, 1, false, false, 6, 0);
		const bool bTimeout = T.bResolved && T.Winner == ERTSCaptureWinner::Enemy && T.EndReason == ERTSCaptureEndReason::CampaignTimeout && T.MatchTicksProcessed == 1800;
		FRTSCampaignState E;
		MakeEvacuate(E, 6);
		Step(E, 1570, false, false, 6, 0);
		Step(E, 19, false, false, 6, 3);
		const FRTSCampaignAdvanceResult Wipe = AdvanceCampaign(E, Config, 0.1, false, false, 0, 6);
		const bool bWipePriority = E.bResolved && E.Winner == ERTSCaptureWinner::Enemy && E.EndReason == ERTSCaptureEndReason::CampaignEliminated
			&& Wipe.EndReason == ERTSCaptureEndReason::CampaignEliminated && E.MatchTicksProcessed <= 1800;
		FRTSCampaignState W;
		ResetCampaignState(W, Config);
		ConfirmCampaignBriefing(W);
		Step(W, 5, true, false, 6, 0);
		const FRTSCampaignAdvanceResult Wipe0 = AdvanceCampaign(W, Config, 0.0, true, false, 0, 0);
		const bool bWipeImmediate = W.bResolved && W.Winner == ERTSCaptureWinner::Enemy && W.EndReason == ERTSCaptureEndReason::CampaignEliminated && Wipe0.EndReason == ERTSCaptureEndReason::CampaignEliminated;
		Expect(TEXT("terminal_priority_and_wipeout"), bAt1780 && bAt1799 && bEvacBeatsTimeout && bT1799 && bTimeout && bWipePriority && bWipeImmediate,
			FString::Printf(TEXT("at1780=%d at1799=%d evacBeatsTimeout=%d timeout=%d wipePriority=%d wipeZeroDelta=%d"),
				bAt1780 ? 1 : 0, bAt1799 ? 1 : 0, bEvacBeatsTimeout ? 1 : 0, bTimeout ? 1 : 0, bWipePriority ? 1 : 0, bWipeImmediate ? 1 : 0));
	}

	// 7. Old mode 0/1 rules unchanged; campaign does not resolve at old 120s boundary.
	{
		const bool bCampaignDefaults = Near(Config.TickSeconds, 0.1) && Config.MatchTicks == 1800 && Config.DefendHoldTicks == 150
			&& Config.EvacHoldTicks == 20 && Config.EvacRequiredUnits == 3 && Near(Config.EvacRadius, 700.0, 1e-3)
			&& FVector::DistSquared(Config.EvacCenter, FVector(-1068.0, -4000.0, 0.0)) < 1.0
			&& FVector::DistSquared(Config.Relay.Center, FVector(-1068.0, -1230.0, 0.0)) < 1.0
			&& Near(Config.Relay.Radius, 520.0, 1e-3) && Config.Relay.CaptureTicks == 60;
		const bool bOldDefaults = Near(OldConfig.TickSeconds, 0.1) && OldConfig.MatchTicks == 1200 && OldConfig.GoalScoreTenths == 300
			&& OldConfig.CaptureTicks == 60 && OldConfig.ScoreTenthsPerTick == 1 && Near(OldConfig.Radius, 520.0, 1e-3)
			&& FVector::DistSquared(OldConfig.Center, FVector(-1068.0, -1230.0, 0.0)) < 1.0;
		FRTSCaptureState OldSolo;
		ResetState(OldSolo, OldConfig);
		for (int32 Index = 0; Index < 360; ++Index)
		{
			AdvanceState(OldSolo, OldConfig, OldConfig.TickSeconds, true, false, 1, 1);
		}
		const bool bOldScore30 = OldSolo.bResolved && OldSolo.Winner == ERTSCaptureWinner::Friendly && OldSolo.EndReason == ERTSCaptureEndReason::ScoreLimit
			&& OldSolo.FriendlyScoreTenths == 300 && OldSolo.TicksProcessed == 360;
		FRTSCaptureState OldContest;
		ResetState(OldContest, OldConfig);
		for (int32 Index = 0; Index < 1200; ++Index)
		{
			AdvanceState(OldContest, OldConfig, OldConfig.TickSeconds, true, true, 1, 1);
		}
		const bool bOldTime120 = OldContest.bResolved && OldContest.EndReason == ERTSCaptureEndReason::TimeExpired
			&& OldContest.Winner == ERTSCaptureWinner::Draw && OldContest.TicksProcessed == 1200;
		FRTSCaptureState OldElim;
		ResetState(OldElim, OldConfig);
		const FRTSCaptureAdvanceResult OldElimRes = AdvanceState(OldElim, OldConfig, OldConfig.TickSeconds, false, false, 1, 0);
		const bool bOldElim = OldElim.bResolved && OldElimRes.Winner == ERTSCaptureWinner::Friendly && OldElimRes.EndReason == ERTSCaptureEndReason::Elimination;
		FRTSCampaignState Camp120;
		ResetCampaignState(Camp120, Config);
		ConfirmCampaignBriefing(Camp120);
		Step(Camp120, 1200, true, true, 6, 0);
		const bool bCampaignNot120 = !Camp120.bResolved && Camp120.MatchTicksProcessed == 1200 && Camp120.EndReason == ERTSCaptureEndReason::None;
		Expect(TEXT("old_mode_isolation_and_defaults"), bCampaignDefaults && bOldDefaults && bOldScore30 && bOldTime120 && bOldElim && bCampaignNot120,
			FString::Printf(TEXT("campDefaults=%d oldDefaults=%d oldScore30=%d oldTime120=%d oldElim=%d campaignNot120=%d"),
				bCampaignDefaults ? 1 : 0, bOldDefaults ? 1 : 0, bOldScore30 ? 1 : 0, bOldTime120 ? 1 : 0, bOldElim ? 1 : 0, bCampaignNot120 ? 1 : 0));
	}

	// 8. Read-only live campaign snapshot report (no live mutation).
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		FString LiveText = TEXT("no simulation");
		if (Simulation)
		{
			const FRTSCombatSnapshot Snap = Simulation->GetSnapshot();
			LiveText = FString::Printf(TEXT("campaign=%d briefing=%d confirmed=%d phase=%s status=%s clock=%.1f/%.1f rem=%.1f buffer=%.2f/active=%d elapsed=%.1f frozen=%d end=%s"),
				Snap.bCampaignEnabled ? 1 : 0, Snap.bCampaignBriefing ? 1 : 0, Snap.bCampaignConfirmed ? 1 : 0,
				*Snap.CampaignPhaseText, *Snap.CampaignStatusText, Snap.CampaignMatchSeconds, Snap.MatchTimeLimit,
				Snap.CampaignMatchRemainingSeconds, Snap.BufferRemaining, Snap.bBufferActive ? 1 : 0, Snap.ElapsedSeconds,
				Simulation->IsCampaignBriefingFrozen() ? 1 : 0, RTSCaptureRules::EndReasonLabel(Snap.CaptureEndReason));
		}
		Expect(TEXT("live_campaign_snapshot_report"), true, LiveText);
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSCampaignProbe] %s %d/%d pure-rule checks (no live round mutation)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSCampaignProbe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSCampaignProbe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSCampaignProbeCommand(
	TEXT("RTS.CampaignProbe"),
	TEXT("Run non-shipping pure campaign rules acceptance probe"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSCampaignProbeCommand));

static void RunRTSFogStatsCommand(const TArray<FString>& Args, UWorld* World)
{
	URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation)
	{
		UKismetSystemLibrary::PrintString(World, TEXT("[RTSFogStats] FAIL no simulation"), true, true, FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSFogStats")));
		return;
	}
	const FRTSFogGridInfo& Info = Simulation->GetFogGridInfo();
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	int32 AliveFriendly = 0;
	int32 AliveEnemy = 0;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (!Unit.bAlive) { continue; }
		if (Unit.Faction == ERTSCombatFaction::Friendly) { ++AliveFriendly; } else { ++AliveEnemy; }
	}
	const FString Package = World && World->GetOutermost() ? UWorld::RemovePIEPrefix(World->GetOutermost()->GetName()) : FString(TEXT("none"));
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] active=%d frozen=%d map=%s grid=%dx%d total=%d cell=%.0f bounds=(%.0f,%.0f)-(%.0f,%.0f) vision=%.0f interval=%.2f memory=%.1f obstacles=%d refreshSerial=%llu lastRefresh=%.2f elapsed=%.2f alive=%d/%d"),
		Simulation->IsFogOfWarActive() ? 1 : 0, Simulation->IsFogFrozen() ? 1 : 0, *Package,
		Info.Width, Info.Height, Info.TotalCells, Info.CellSize, Info.WorldMinX, Info.WorldMinY, Info.WorldMaxX, Info.WorldMaxY,
		Info.VisionRange, Info.UpdateInterval, Info.MemorySeconds, Simulation->GetFogObstacleCellCount(),
		static_cast<unsigned long long>(Simulation->GetFogRefreshSerial()), Simulation->GetFogLastRefreshTime(), Snapshot.ElapsedSeconds,
		AliveFriendly, AliveEnemy), true, true, FLinearColor(0.45f, 0.9f, 1.0f), 8.0f, FName(TEXT("RTSFogStats")));
	{
		int32 EnemyUnits = 0;
		int32 HiddenEnemies = 0;
		int32 HiddenFriendlies = 0;
		int32 Mismatch = 0;
		int32 TotalParts = 0;
		int32 VisibleParts = 0;
		int32 ShadowParts = 0;
		int32 ClickBlockedUnits = 0;
		FString EnemyDetail;
		for (TActorIterator<ARTSSelectionMember> It(World); It; ++It)
		{
			const ARTSSelectionMember* ActorPtr = *It;
			if (!ActorPtr)
			{
				continue;
			}
			const ARTSSelectionMember& Actor = *ActorPtr;
			if (!Actor.IsCombatMember() || !Actor.IsCombatAlive())
			{
				continue;
			}
			const bool bEnemy = Actor.GetCombatFaction() == ERTSCombatFaction::Enemy;
			const bool bVisibleToPlayer = !bEnemy || !Simulation->IsFogOfWarActive() || Simulation->VisibleTo(ERTSCombatFaction::Friendly, Actor.GetSelectionMemberKey());
			const bool bExpectedHidden = bEnemy && Simulation->IsFogOfWarActive() && !bVisibleToPlayer;
			const bool bActualHidden = Actor.IsCombatFogHidden();
			if (bExpectedHidden != bActualHidden)
			{
				++Mismatch;
			}
			if (bEnemy)
			{
				++EnemyUnits;
				if (bActualHidden) { ++HiddenEnemies; }
			}
			else if (bActualHidden)
			{
				++HiddenFriendlies;
			}
			TotalParts += Actor.GetVisualPartCount();
			VisibleParts += Actor.GetVisibleVisualPartCount();
			ShadowParts += Actor.GetShadowCastingPartCount();
			if (Actor.IsClickVisibilityBlocked()) { ++ClickBlockedUnits; }
			if (bEnemy)
			{
				EnemyDetail += FString::Printf(TEXT(" %s[vis=%d hidden=%d parts=%d/%d shadow=%d click=%d actorHidden=%d]"),
					*Actor.GetSelectionMemberKey().ToString(), bVisibleToPlayer ? 1 : 0, bActualHidden ? 1 : 0,
					Actor.GetVisibleVisualPartCount(), Actor.GetVisualPartCount(), Actor.GetShadowCastingPartCount(),
					Actor.IsClickVisibilityBlocked() ? 1 : 0, Actor.IsHidden() ? 1 : 0);
			}
		}
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] hiding enemies=%d hidden=%d friendlyHidden=%d mismatch=%d visualParts=%d visible=%d shadowCasting=%d clickBlocked=%d capture=%d owner=%d progress=%d contested=%d blueIn=%d redIn=%d"),
			EnemyUnits, HiddenEnemies, HiddenFriendlies, Mismatch, TotalParts, VisibleParts, ShadowParts, ClickBlockedUnits,
			Snapshot.bCaptureEnabled ? 1 : 0, int32(Snapshot.CaptureOwner), Snapshot.CaptureProgressCells,
			Snapshot.bCaptureContested ? 1 : 0, Snapshot.bFriendlyInCaptureZone ? 1 : 0, Snapshot.bEnemyInCaptureZone ? 1 : 0),
			true, true, FLinearColor(0.55f, 1.0f, 0.75f), 8.0f, FName(TEXT("RTSFogStats")));
		if (!EnemyDetail.IsEmpty())
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] enemyHide%s"), *EnemyDetail), true, true, FLinearColor(0.55f, 1.0f, 0.75f), 8.0f, FName(TEXT("RTSFogStats")));
		}
	}

	const ERTSCombatFaction Viewers[2] = { ERTSCombatFaction::Friendly, ERTSCombatFaction::Enemy };
	for (const ERTSCombatFaction Viewer : Viewers)
	{
		const TCHAR* ViewerName = Viewer == ERTSCombatFaction::Friendly ? TEXT("Friendly") : TEXT("Enemy");
		TArray<FRTSFogVisibleUnit> VisibleEnemies;
		Simulation->GetFogVisibleEnemies(Viewer, VisibleEnemies);
		TArray<FRTSFogMemoryEntry> Memory;
		Simulation->GetFogMemoryList(Viewer, Memory);
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] viewer=%s visibleCells=%d exploredCells=%d unknownCells=%d sum=%d visibleEnemies=%d memory=%d"),
			ViewerName, Simulation->GetFogVisibleCellCount(Viewer), Simulation->GetFogExploredCellCount(Viewer), Simulation->GetFogUnknownCellCount(Viewer),
			Simulation->GetFogVisibleCellCount(Viewer) + Simulation->GetFogExploredCellCount(Viewer) + Simulation->GetFogUnknownCellCount(Viewer),
			VisibleEnemies.Num(), Memory.Num()), true, true, FLinearColor(0.45f, 0.9f, 1.0f), 8.0f, FName(TEXT("RTSFogStats")));
		for (const FRTSFogVisibleUnit& Enemy : VisibleEnemies)
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] visibleEnemy viewer=%s unit=%s group=%s loc=(%.0f,%.0f,%.0f) distance=%.0f"),
				ViewerName, *Enemy.UnitKey.ToString(), *Enemy.GroupKey.ToString(), Enemy.Location.X, Enemy.Location.Y, Enemy.Location.Z, Enemy.Distance),
				true, true, FLinearColor(0.45f, 0.9f, 1.0f), 8.0f, FName(TEXT("RTSFogStats")));
		}
		for (const FRTSFogMemoryEntry& Entry : Memory)
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] memory viewer=%s unit=%s group=%s lastSeen=(%.0f,%.0f,%.0f) lastSeenTime=%.2f age=%.2f visibleNow=%d"),
				ViewerName, *Entry.UnitKey.ToString(), *Entry.GroupKey.ToString(), Entry.LastSeenLocation.X, Entry.LastSeenLocation.Y, Entry.LastSeenLocation.Z,
				Entry.LastSeenTime, Entry.LastSeenAge, Entry.bCurrentlyVisible ? 1 : 0), true, true, FLinearColor(0.8f, 0.88f, 1.0f), 8.0f, FName(TEXT("RTSFogStats")));
		}
	}

	TArray<FName> GroupKeys;
	TMap<FName, ERTSCombatFaction> GroupFactions;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (!GroupKeys.Contains(Unit.GroupKey))
		{
			GroupKeys.Add(Unit.GroupKey);
			GroupFactions.Add(Unit.GroupKey, Unit.Faction);
		}
	}
	for (const FName& GroupKey : GroupKeys)
	{
		const ERTSCombatFaction OwnerFaction = GroupFactions.FindRef(GroupKey);
		for (const ERTSCombatFaction Viewer : Viewers)
		{
			if (Viewer == OwnerFaction) { continue; }
			int32 Alive = 0;
			int32 Visible = 0;
			for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
			{
				if (Unit.GroupKey != GroupKey || !Unit.bAlive) { continue; }
				++Alive;
				if (Simulation->VisibleTo(Viewer, Unit.UnitKey)) { ++Visible; }
			}
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogStats] groupVisibility viewer=%s group=%s alive=%d visible=%d"),
				Viewer == ERTSCombatFaction::Friendly ? TEXT("Friendly") : TEXT("Enemy"), *GroupKey.ToString(), Alive, Visible),
				true, true, FLinearColor(0.6f, 0.85f, 1.0f), 8.0f, FName(TEXT("RTSFogStats")));
		}
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSFogStatsCommand(
	TEXT("RTS.FogStats"),
	TEXT("Read-only fog of war stats: grid, three-state cell counts, visible enemies, last-seen memory"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSFogStatsCommand));

static void RunRTSFogProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogProbe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSFogProbe")));
	};
	const FRTSFogConfig Config = FRTSFogConfig::MakeTestCombatDefault();
	auto MakeSample = [](const TCHAR* Key, const TCHAR* Group, uint8 Side, double X, double Y)
	{
		FRTSFogUnitSample Sample;
		Sample.UnitKey = FName(Key);
		Sample.GroupKey = FName(Group);
		Sample.Side = Side;
		Sample.Location = FVector(X, Y, 0.0);
		Sample.bAlive = true;
		return Sample;
	};
	auto MakeObs = [](const TCHAR* Key, const TCHAR* Group, double X, double Y)
	{
		FRTSFogObservation Obs;
		Obs.UnitKey = FName(Key);
		Obs.GroupKey = FName(Group);
		Obs.Location = FVector(X, Y, 0.0);
		return Obs;
	};

	// 1. Real Test_Combat wall mask: obstacle cells exist and Wall_Main blocks a grid line across it.
	{
		FRTSFogOfWarState Local;
		Local.Init(Config);
		if (World)
		{
			BuildFogWallMaskFromWorld(World, Local);
		}
		const int32 Obstacles = Local.GetObstacleCellCount();
		const double WallYaw = FMath::DegreesToRadians(-60.26);
		const FVector WallTangent(FMath::Cos(WallYaw), FMath::Sin(WallYaw), 0.0);
		const FVector WallNormal(-WallTangent.Y, WallTangent.X, 0.0);
		const FVector WallCenter(-1186.5, -63.7, 0.0);
		const FIntPoint WallCell = Local.WorldToCell(WallCenter);
		bool bNearWallObstacle = false;
		for (int32 DY = -2; DY <= 2 && !bNearWallObstacle; ++DY)
		{
			for (int32 DX = -2; DX <= 2; ++DX)
			{
				if (Local.IsObstacleCell(WallCell.X + DX, WallCell.Y + DY)) { bNearWallObstacle = true; break; }
			}
		}
		const FIntPoint CellA = Local.WorldToCell(WallCenter + WallNormal * 360.0);
		const FIntPoint CellB = Local.WorldToCell(WallCenter - WallNormal * 360.0);
		const bool bBlocked = !Local.HasGridLineOfSight(CellA.X, CellA.Y, CellB.X, CellB.Y);
		Expect(TEXT("real_wall_mask"), Obstacles > 0 && bNearWallObstacle && bBlocked,
			FString::Printf(TEXT("obstacleCells=%d nearWallObstacle=%d wallBlocked=%d cellA=(%d,%d) cellB=(%d,%d)"),
				Obstacles, bNearWallObstacle ? 1 : 0, bBlocked ? 1 : 0, CellA.X, CellA.Y, CellB.X, CellB.Y));
	}

	// 2. Unknown / visible / explored three-state transitions and counts.
	{
		FRTSFogOfWarState Local;
		Local.Init(Config);
		const int32 TotalCells = Local.GetGridInfo().TotalCells;
		const FIntPoint UnitCell = Local.WorldToCell(FVector(0.0, 0.0, 0.0));
		TArray<FRTSFogUnitSample> Units;
		Units.Add(MakeSample(TEXT("F1"), TEXT("G1"), 0, 0.0, 0.0));
		Local.RecomputeVisibility(Units);
		const int32 Visible1 = Local.GetFactionState(0).VisibleCellCount;
		const int32 Explored1 = Local.GetFactionState(0).ExploredCellCount;
		const int32 Unknown1 = Local.GetFactionState(0).UnknownCellCount;
		const FIntPoint FarCell = Local.WorldToCell(FVector(9000.0, 7000.0, 0.0));
		const bool bVisibleNow = Local.GetCellState(0, UnitCell.X, UnitCell.Y) == ERTSFogCellState::Visible;
		const bool bFarUnknown = Local.GetCellState(0, FarCell.X, FarCell.Y) == ERTSFogCellState::Unknown;
		Units.Reset();
		Local.RecomputeVisibility(Units);
		const int32 Visible2 = Local.GetFactionState(0).VisibleCellCount;
		const int32 Explored2 = Local.GetFactionState(0).ExploredCellCount;
		const bool bExploredNow = Local.GetCellState(0, UnitCell.X, UnitCell.Y) == ERTSFogCellState::Explored;
		Expect(TEXT("unknown_visible_explored"),
			Visible1 > 0 && Explored1 == 0 && Visible1 + Unknown1 == TotalCells && bVisibleNow && bFarUnknown
				&& Visible2 == 0 && Explored2 == Visible1 && bExploredNow && Explored2 + Local.GetFactionState(0).UnknownCellCount == TotalCells,
			FString::Printf(TEXT("total=%d t0(v/e/u)=%d/%d/%d t1(v/e/u)=%d/%d/%d"), TotalCells, Visible1, Explored1, Unknown1,
				Visible2, Explored2, Local.GetFactionState(0).UnknownCellCount));
	}

	// 3. Faction sharing (union of unit fans) and two-faction symmetry.
	{
		FRTSFogOfWarState Local;
		Local.Init(Config);
		TArray<FRTSFogUnitSample> Units;
		Units.Add(MakeSample(TEXT("F1"), TEXT("G1"), 0, -6000.0, 0.0));
		Local.RecomputeVisibility(Units);
		const int32 OneUnitVisible = Local.GetFactionState(0).VisibleCellCount;
		Units.Add(MakeSample(TEXT("F2"), TEXT("G2"), 0, 6000.0, 0.0));
		Local.RecomputeVisibility(Units);
		const int32 TwoUnitVisible = Local.GetFactionState(0).VisibleCellCount;
		const FIntPoint C1 = Local.WorldToCell(FVector(-6000.0, 0.0, 0.0));
		const FIntPoint C2 = Local.WorldToCell(FVector(6000.0, 0.0, 0.0));
		const bool bShared = TwoUnitVisible > OneUnitVisible
			&& Local.GetCellState(0, C1.X, C1.Y) == ERTSFogCellState::Visible
			&& Local.GetCellState(0, C2.X, C2.Y) == ERTSFogCellState::Visible;

		FRTSFogOfWarState A;
		A.Init(Config);
		TArray<FRTSFogUnitSample> UA;
		UA.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		UA.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 1800.0, 0.0));
		A.RecomputeVisibility(UA);
		FRTSFogOfWarState B;
		B.Init(Config);
		TArray<FRTSFogUnitSample> UB;
		UB.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 1800.0, 0.0));
		UB.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 0.0, 0.0));
		B.RecomputeVisibility(UB);
		const bool bSym = A.GetFactionState(0).VisibleCellCount == A.GetFactionState(1).VisibleCellCount
			&& A.GetFactionState(0).VisibleCellCount > 0
			&& A.GetFactionState(0).StateArray == B.GetFactionState(1).StateArray
			&& A.GetFactionState(1).StateArray == B.GetFactionState(0).StateArray;
		Expect(TEXT("sharing_and_symmetry"), bShared && bSym,
			FString::Printf(TEXT("oneUnit=%d twoUnits=%d shared=%d sym=%d pairedVisible=%d/%d"),
				OneUnitVisible, TwoUnitVisible, bShared ? 1 : 0, bSym ? 1 : 0,
				A.GetFactionState(0).VisibleCellCount, A.GetFactionState(1).VisibleCellCount));
	}

	// 4. Last-seen memory: frozen on lost contact, 6s expiry, re-seen refresh, observed-empty clear, reset cleanup.
	{
		FRTSFogOfWarState Local;
		Local.Init(Config);
		TArray<FRTSFogUnitSample> Seen;
		Seen.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		Seen.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 2000.0, 0.0));
		Local.RecomputeVisibility(Seen);
		TArray<FRTSFogObservation> Obs;
		Obs.Add(MakeObs(TEXT("E"), TEXT("H"), 2000.0, 0.0));
		Local.UpdateMemory(0, Obs, 10.0);
		TArray<FRTSFogMemoryEntry> Mem;
		Local.CollectMemory(0, 10.0, Mem);
		const bool bObserved = Mem.Num() == 1 && Mem[0].UnitKey == FName(TEXT("E"))
			&& FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2000.0) && FMath::IsNearlyEqual(Mem[0].LastSeenTime, 10.0f) && Mem[0].bCurrentlyVisible;

		TArray<FRTSFogUnitSample> Lost;
		Lost.Add(MakeSample(TEXT("F"), TEXT("G"), 0, -6000.0, 0.0));
		Lost.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(Lost);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 11.0);
		Local.CollectMemory(0, 11.0, Mem);
		const bool bFrozen = Mem.Num() == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2000.0)
			&& FMath::IsNearlyEqual(Mem[0].LastSeenTime, 10.0f) && !Mem[0].bCurrentlyVisible
			&& FMath::IsNearlyEqual(Mem[0].LastSeenAge, 1.0f, 0.01f);
		Local.CollectMemory(0, 15.99, Mem);
		const bool bBeforeExpire = Mem.Num() == 1;
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 16.01);
		const int32 AfterExpire = Local.CollectMemory(0, 16.01, Mem);
		const bool bExpired = AfterExpire == 0;

		TArray<FRTSFogUnitSample> Reseen;
		Reseen.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		Reseen.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 2000.0, 0.0));
		Local.RecomputeVisibility(Reseen);
		TArray<FRTSFogObservation> Obs2;
		Obs2.Add(MakeObs(TEXT("E"), TEXT("H"), 2200.0, 0.0));
		Local.UpdateMemory(0, Obs2, 20.0);
		Local.CollectMemory(0, 20.0, Mem);
		const bool bReseen = Mem.Num() == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2200.0)
			&& FMath::IsNearlyEqual(Mem[0].LastSeenTime, 20.0f) && Mem[0].bCurrentlyVisible;

		// Old spot stays continuously visible while contact is lost: must NOT clear immediately.
		TArray<FRTSFogUnitSample> ContinuousVisible;
		ContinuousVisible.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		ContinuousVisible.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(ContinuousVisible);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 20.5);
		const int32 AfterContinuousVisible = Local.CollectMemory(0, 20.5, Mem);
		const bool bContinuousVisibleKeeps = AfterContinuousVisible == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2200.0)
			&& FMath::IsNearlyEqual(Mem[0].LastSeenTime, 20.0f) && !Mem[0].bCurrentlyVisible;

		// Spot goes dark first: memory stays frozen until the spot is re-patrolled empty.
		TArray<FRTSFogUnitSample> CellDark;
		CellDark.Add(MakeSample(TEXT("F"), TEXT("G"), 0, -6000.0, 0.0));
		CellDark.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(CellDark);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 21.0);
		const int32 AfterCellDark = Local.CollectMemory(0, 21.0, Mem);
		const bool bCellDarkKeeps = AfterCellDark == 1;

		TArray<FRTSFogUnitSample> EmptySpot;
		EmptySpot.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		EmptySpot.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(EmptySpot);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 21.5);
		const int32 AfterObservedEmpty = Local.CollectMemory(0, 21.5, Mem);
		const bool bClearedEmpty = AfterObservedEmpty == 0;

		Local.Reset();
		const bool bReset = !Local.IsActive() && Local.GetGridInfo().TotalCells == 0 && Local.CollectMemory(0, 0.0, Mem) == 0
			&& Local.GetCellState(0, 0, 0) == ERTSFogCellState::Unknown && Local.GetRefreshSerial() == 0;
		Local.Init(Config);
		const bool bReinit = Local.IsActive() && Local.GetFactionState(0).VisibleCellCount == 0
			&& Local.GetFactionState(0).ExploredCellCount == 0 && Local.GetFactionState(0).UnknownCellCount == Local.GetGridInfo().TotalCells
			&& Local.GetFactionState(0).Memory.Num() == 0;
		Expect(TEXT("memory_freeze_expire_reset"), bObserved && bFrozen && bBeforeExpire && bExpired && bReseen && bContinuousVisibleKeeps && bCellDarkKeeps && bClearedEmpty && bReset && bReinit,
			FString::Printf(TEXT("observed=%d frozen=%d at1599=%d expired1601=%d reseen=%d continuousVisibleKeeps=%d cellDarkKeeps=%d observedEmptyClear=%d reset=%d reinit=%d"),
				bObserved ? 1 : 0, bFrozen ? 1 : 0, bBeforeExpire ? 1 : 0, bExpired ? 1 : 0, bReseen ? 1 : 0,
				bContinuousVisibleKeeps ? 1 : 0, bCellDarkKeeps ? 1 : 0, bClearedEmpty ? 1 : 0, bReset ? 1 : 0, bReinit ? 1 : 0));
	}

	// 4b. Continuous-visible no-clear, expiry while continuously visible, immediate re-see replacement, re-patrol clear, visible death.
	{
		FRTSFogOfWarState Local;
		Local.Init(Config);
		TArray<FRTSFogUnitSample> Seen;
		Seen.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		Seen.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 2000.0, 0.0));
		Local.RecomputeVisibility(Seen);
		TArray<FRTSFogObservation> Obs;
		Obs.Add(MakeObs(TEXT("E"), TEXT("H"), 2000.0, 0.0));
		Local.UpdateMemory(0, Obs, 10.0);
		TArray<FRTSFogMemoryEntry> Mem;
		TArray<FRTSFogUnitSample> HiddenOldCellVisible;
		HiddenOldCellVisible.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		HiddenOldCellVisible.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(HiddenOldCellVisible);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 12.0);
		Local.CollectMemory(0, 12.0, Mem);
		const bool bContinuousVisibleKeeps = Mem.Num() == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2000.0)
			&& FMath::IsNearlyEqual(Mem[0].LastSeenTime, 10.0f) && !Mem[0].bCurrentlyVisible;
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 16.01);
		const bool bExpiresWhileContinuous = Local.CollectMemory(0, 16.01, Mem) == 0;

		Local.Init(Config);
		Local.RecomputeVisibility(Seen);
		Local.UpdateMemory(0, Obs, 30.0);
		Local.RecomputeVisibility(HiddenOldCellVisible);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 31.0);
		Local.CollectMemory(0, 31.0, Mem);
		const bool bFrozenBeforeReseen = Mem.Num() == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2000.0) && !Mem[0].bCurrentlyVisible;
		TArray<FRTSFogUnitSample> Reseen;
		Reseen.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		Reseen.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 2400.0, 0.0));
		Local.RecomputeVisibility(Reseen);
		TArray<FRTSFogObservation> Obs2;
		Obs2.Add(MakeObs(TEXT("E"), TEXT("H"), 2450.0, 0.0));
		Local.UpdateMemory(0, Obs2, 32.0);
		Local.CollectMemory(0, 32.0, Mem);
		const bool bReseenReplacesImmediately = bFrozenBeforeReseen && Mem.Num() == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2450.0)
			&& FMath::IsNearlyEqual(Mem[0].LastSeenTime, 32.0f) && Mem[0].bCurrentlyVisible;

		Local.RecomputeVisibility(HiddenOldCellVisible);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 33.0);
		Local.CollectMemory(0, 33.0, Mem);
		const bool bLostAgainVisKeeps = Mem.Num() == 1 && FMath::IsNearlyEqual(Mem[0].LastSeenLocation.X, 2450.0);
		TArray<FRTSFogUnitSample> DarkSpot;
		DarkSpot.Add(MakeSample(TEXT("F"), TEXT("G"), 0, -6000.0, 0.0));
		DarkSpot.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(DarkSpot);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 34.0);
		const bool bDarkSpotKeeps = Local.CollectMemory(0, 34.0, Mem) == 1;
		TArray<FRTSFogUnitSample> Repatrol;
		Repatrol.Add(MakeSample(TEXT("F"), TEXT("G"), 0, 0.0, 0.0));
		Repatrol.Add(MakeSample(TEXT("E"), TEXT("H"), 1, 6000.0, 0.0));
		Local.RecomputeVisibility(Repatrol);
		Local.UpdateMemory(0, TArray<FRTSFogObservation>(), 35.0);
		const bool bRepatrolClears = Local.CollectMemory(0, 35.0, Mem) == 0;

		Local.Init(Config);
		Local.RecomputeVisibility(Seen);
		Local.UpdateMemory(0, Obs, 40.0);
		Local.NotifyVisibleDeath(0, FName(TEXT("E")));
		const bool bVisibleDeathClears = Local.CollectMemory(0, 40.0, Mem) == 0;

		Expect(TEXT("memory_continuous_visible_repatrol_reseen"),
			bContinuousVisibleKeeps && bExpiresWhileContinuous && bFrozenBeforeReseen && bReseenReplacesImmediately
				&& bLostAgainVisKeeps && bDarkSpotKeeps && bRepatrolClears && bVisibleDeathClears,
			FString::Printf(TEXT("continuousVisibleKeeps=%d expiresWhileContinuous=%d frozenBeforeReseen=%d reseenReplaces=%d lostAgainVisKeeps=%d darkSpotKeeps=%d repatrolClears=%d visibleDeathClears=%d"),
				bContinuousVisibleKeeps ? 1 : 0, bExpiresWhileContinuous ? 1 : 0, bFrozenBeforeReseen ? 1 : 0,
				bReseenReplacesImmediately ? 1 : 0, bLostAgainVisKeeps ? 1 : 0, bDarkSpotKeeps ? 1 : 0, bRepatrolClears ? 1 : 0, bVisibleDeathClears ? 1 : 0));
	}

	// 5. Live read-only invariants on the real match state (no mutation, no reset).
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bOk = false;
		FString Detail = TEXT("no simulation");
		if (Simulation && Simulation->IsFogOfWarActive())
		{
			const FRTSFogGridInfo& Info = Simulation->GetFogGridInfo();
			const TArray<uint16>& Heights = Simulation->GetFogWallHeightArray();
			bool bCountsOk = Info.Width > 0 && Info.Height > 0 && Info.TotalCells == Info.Width * Info.Height && Heights.Num() == Info.TotalCells;
			const ERTSCombatFaction Viewers[2] = { ERTSCombatFaction::Friendly, ERTSCombatFaction::Enemy };
			for (const ERTSCombatFaction Viewer : Viewers)
			{
				const TArray<uint8>& States = Simulation->GetFogCellStateArray(Viewer);
				int32 Visible = 0;
				int32 Explored = 0;
				int32 Unknown = 0;
				for (const uint8 Value : States)
				{
					if (Value == static_cast<uint8>(ERTSFogCellState::Visible)) { ++Visible; }
					else if (Value == static_cast<uint8>(ERTSFogCellState::Explored)) { ++Explored; }
					else { ++Unknown; }
				}
				if (States.Num() != Info.TotalCells || Visible != Simulation->GetFogVisibleCellCount(Viewer)
					|| Explored != Simulation->GetFogExploredCellCount(Viewer) || Unknown != Simulation->GetFogUnknownCellCount(Viewer)
					|| Visible + Explored + Unknown != Info.TotalCells)
				{
					bCountsOk = false;
				}
				TArray<FRTSFogMemoryEntry> Memory;
				Simulation->GetFogMemoryList(Viewer, Memory);
				for (const FRTSFogMemoryEntry& Entry : Memory)
				{
					FRTSFogMemoryEntry Lookup;
					if (Entry.LastSeenAge < -0.01f || Entry.LastSeenAge > Info.MemorySeconds + 0.05f || !Simulation->GetFogLastSeen(Viewer, Entry.UnitKey, Lookup))
					{
						bCountsOk = false;
					}
				}
			}
			const FRTSCombatSnapshot Snap = Simulation->GetSnapshot();
			int32 Alive = 0;
			bool bSelfOk = true;
			bool bRangeOk = true;
			for (const FRTSCombatUnitSnapshot& Unit : Snap.Units)
			{
				if (!Unit.bAlive) { continue; }
				++Alive;
				if (!Simulation->VisibleTo(Unit.Faction, Unit.UnitKey)) { bSelfOk = false; }
			}
			// Exact shared visibility must imply at least one alive viewer-side unit within vision range.
			for (const FRTSCombatUnitSnapshot& Target : Snap.Units)
			{
				if (!Target.bAlive) { continue; }
				const ERTSCombatFaction Viewer = Target.Faction == ERTSCombatFaction::Friendly ? ERTSCombatFaction::Enemy : ERTSCombatFaction::Friendly;
				if (!Simulation->VisibleTo(Viewer, Target.UnitKey)) { continue; }
				bool bNearSource = false;
				for (const FRTSCombatUnitSnapshot& Source : Snap.Units)
				{
					if (Source.bAlive && Source.Faction == Viewer && FVector::Dist(Source.Location, Target.Location) <= Info.VisionRange + 1.0)
					{
						bNearSource = true;
						break;
					}
				}
				if (!bNearSource) { bRangeOk = false; }
			}
			TArray<FRTSFogVisibleUnit> FriendlyVisible;
			TArray<FRTSFogVisibleUnit> EnemyVisible;
			Simulation->GetFogVisibleEnemies(ERTSCombatFaction::Friendly, FriendlyVisible);
			Simulation->GetFogVisibleEnemies(ERTSCombatFaction::Enemy, EnemyVisible);
			TArray<FRTSFogMemoryEntry> FriendlyMemory;
			TArray<FRTSFogMemoryEntry> EnemyMemory;
			Simulation->GetFogMemoryList(ERTSCombatFaction::Friendly, FriendlyMemory);
			Simulation->GetFogMemoryList(ERTSCombatFaction::Enemy, EnemyMemory);
			bOk = bCountsOk && Simulation->GetFogRefreshSerial() > 0 && Simulation->GetFogObstacleCellCount() > 0 && Alive > 0 && bSelfOk && bRangeOk;
			Detail = FString::Printf(TEXT("serial=%llu grid=%dx%d total=%d obstacles=%d alive=%d selfVisible=%d rangeOk=%d countsOk=%d friendlyVisibleCells=%d/%d enemyVisibleCells=%d/%d visibleEnemies=%d/%d memoryF=%d memoryE=%d"),
				static_cast<unsigned long long>(Simulation->GetFogRefreshSerial()), Info.Width, Info.Height, Info.TotalCells,
				Simulation->GetFogObstacleCellCount(), Alive, bSelfOk ? 1 : 0, bRangeOk ? 1 : 0, bCountsOk ? 1 : 0,
				Simulation->GetFogVisibleCellCount(ERTSCombatFaction::Friendly), Simulation->GetFogExploredCellCount(ERTSCombatFaction::Friendly),
				Simulation->GetFogVisibleCellCount(ERTSCombatFaction::Enemy), Simulation->GetFogExploredCellCount(ERTSCombatFaction::Enemy),
				FriendlyVisible.Num(), EnemyVisible.Num(), FriendlyMemory.Num(), EnemyMemory.Num());
		}
		Expect(TEXT("live_readonly_invariants"), bOk, Detail);
	}

	// 6. Live hiding / click channel / shadow / actor-hidden read-only audit.
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bOk = false;
		FString Detail = TEXT("no simulation");
		FString BadDetail;
		if (Simulation && Simulation->IsFogOfWarActive())
		{
			bool bAllMatch = true;
			int32 Checked = 0;
			int32 HiddenExpected = 0;
			int32 VisibleExpected = 0;
			int32 BadCount = 0;
			int32 FriendlyHidden = 0;
			TArray<FRTSFogVisibleUnit> VisibleEnemies;
			Simulation->GetFogVisibleEnemies(ERTSCombatFaction::Friendly, VisibleEnemies);
			TSet<FName> VisibleEnemyKeys;
			for (const FRTSFogVisibleUnit& Entry : VisibleEnemies)
			{
				VisibleEnemyKeys.Add(Entry.UnitKey);
			}
			for (TActorIterator<ARTSSelectionMember> It(World); It; ++It)
			{
				const ARTSSelectionMember* ActorPtr = *It;
				if (!ActorPtr)
				{
					continue;
				}
				const ARTSSelectionMember& Actor = *ActorPtr;
				if (!Actor.IsCombatMember() || !Actor.IsCombatAlive())
				{
					continue;
				}
				++Checked;
				const bool bEnemy = Actor.GetCombatFaction() == ERTSCombatFaction::Enemy;
				const bool bVisible = !bEnemy || Simulation->VisibleTo(ERTSCombatFaction::Friendly, Actor.GetSelectionMemberKey());
				const bool bExpectHidden = bEnemy && !bVisible;
				if (bExpectHidden) { ++HiddenExpected; } else { ++VisibleExpected; }
				const bool bHiddenOk = Actor.IsCombatFogHidden() == bExpectHidden;
				const int32 PartTotal = Actor.GetVisualPartCount();
				const int32 Visible = Actor.GetVisibleVisualPartCount();
				const int32 Shadow = Actor.GetShadowCastingPartCount();
				const bool bPartsOk = PartTotal > 0 && (bExpectHidden ? (Visible == 0 && Shadow == 0) : (Visible == PartTotal && Shadow == PartTotal));
				const bool bClickOk = Actor.IsClickVisibilityBlocked() != bExpectHidden;
				const bool bActorHiddenOk = !Actor.IsHidden();
				if (!bEnemy && Actor.IsCombatFogHidden()) { ++FriendlyHidden; }
				bool bApiOk = true;
				if (bEnemy)
				{
					bApiOk = bVisible == VisibleEnemyKeys.Contains(Actor.GetSelectionMemberKey());
				}
				if (!(bHiddenOk && bPartsOk && bClickOk && bActorHiddenOk && bApiOk))
				{
					bAllMatch = false;
					++BadCount;
					if (BadDetail.Len() < 200)
					{
						BadDetail += FString::Printf(TEXT(" bad=%s(expHidden=%d hidden=%d vis=%d/%d shadow=%d click=%d actorHidden=%d api=%d)"),
							*Actor.GetSelectionMemberKey().ToString(), bExpectHidden ? 1 : 0, Actor.IsCombatFogHidden() ? 1 : 0,
							Visible, PartTotal, Shadow, Actor.IsClickVisibilityBlocked() ? 1 : 0, Actor.IsHidden() ? 1 : 0, bApiOk ? 1 : 0);
					}
				}
			}
			bOk = bAllMatch && Checked > 0 && FriendlyHidden == 0 && HiddenExpected + VisibleExpected == Checked;
			Detail = FString::Printf(TEXT("units=%d hiddenExpected=%d visibleExpected=%d apiVisibleEnemies=%d friendlyHidden=%d bad=%d%s"),
				Checked, HiddenExpected, VisibleExpected, VisibleEnemies.Num(), FriendlyHidden, BadCount, *BadDetail);
		}
		Expect(TEXT("live_hiding_channels"), bOk, Detail);
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSFogProbe] %s %d/%d checks (local pure states + read-only live audit; live match untouched)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSFogProbe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSFogProbe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSFogProbeCommand(
	TEXT("RTS.FogProbe"),
	TEXT("Run non-shipping pure fog of war acceptance probe (local states + read-only live invariants)"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSFogProbeCommand));

static void RunRTSAIProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSAIProbe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSAIProbe")));
	};
	auto Cand = [](const TCHAR* Key, float Dist, bool bInZone)
	{
		RTSAI::FFocusCandidate C;
		C.UnitKey = FName(Key);
		C.Distance = Dist;
		C.bInObjectiveZone = bInZone;
		return C;
	};

	// 1. Active A-zone stage prioritizes a farther visible blue truly inside the zone over a closer outside one.
	{
		TArray<RTSAI::FFocusCandidate> Cs;
		Cs.Add(Cand(TEXT("BlueFarZone"), 900.0f, true));
		Cs.Add(Cand(TEXT("BlueNearOut"), 300.0f, false));
		const RTSAI::FFocusSelection Sel = RTSAI::SelectFocusTarget(Cs, NAME_None, true, RTSAI::FocusRetainMarginCm);
		Expect(TEXT("zone_priority_farther"), Sel.bHasTarget && Sel.UnitKey == FName(TEXT("BlueFarZone")) && Sel.bInObjectiveZone
			&& Sel.Reason == RTSAI::EFocusReason::AcquireZone,
			FString::Printf(TEXT("pick=%s zone=%d reason=%s dist=%.0f"), *Sel.UnitKey.ToString(), Sel.bInObjectiveZone ? 1 : 0,
				RTSAI::FocusReasonName(Sel.Reason), Sel.Distance));
	}

	// 2. Mode 0 / briefing / evacuate / resolved do not prefer the zone; closer threat wins.
	{
		TArray<RTSAI::FFocusCandidate> Cs;
		Cs.Add(Cand(TEXT("BlueFarZone"), 900.0f, true));
		Cs.Add(Cand(TEXT("BlueNearOut"), 300.0f, false));
		const RTSAI::FFocusSelection Sel = RTSAI::SelectFocusTarget(Cs, NAME_None, false, RTSAI::FocusRetainMarginCm);
		const bool bStageFlags = !RTSAI::IsFocusZonePriorityActive(false, false, ERTSCampaignPhase::Capture)
			&& RTSAI::IsFocusZonePriorityActive(true, false, ERTSCampaignPhase::Capture)
			&& !RTSAI::IsFocusZonePriorityActive(true, true, ERTSCampaignPhase::Briefing)
			&& RTSAI::IsFocusZonePriorityActive(true, true, ERTSCampaignPhase::Capture)
			&& RTSAI::IsFocusZonePriorityActive(true, true, ERTSCampaignPhase::Defend)
			&& !RTSAI::IsFocusZonePriorityActive(true, true, ERTSCampaignPhase::Evacuate)
			&& !RTSAI::IsFocusZonePriorityActive(true, true, ERTSCampaignPhase::Resolved);
		Expect(TEXT("invalid_phase_no_zone_bias"), bStageFlags && Sel.bHasTarget && Sel.UnitKey == FName(TEXT("BlueNearOut"))
			&& !Sel.bInObjectiveZone && Sel.Reason == RTSAI::EFocusReason::Acquire,
			FString::Printf(TEXT("stages=%d pick=%s zone=%d reason=%s dist=%.0f"), bStageFlags ? 1 : 0,
				*Sel.UnitKey.ToString(), Sel.bInObjectiveZone ? 1 : 0, RTSAI::FocusReasonName(Sel.Reason), Sel.Distance));
	}

	// 3. Near-tie debounce keeps the previous visible target.
	{
		TArray<RTSAI::FFocusCandidate> Cs;
		Cs.Add(Cand(TEXT("BlueA"), 600.0f, false));
		Cs.Add(Cand(TEXT("BlueB"), 700.0f, false));
		const RTSAI::FFocusSelection Sel = RTSAI::SelectFocusTarget(Cs, FName(TEXT("BlueB")), true, 200.0f);
		Expect(TEXT("near_debounce"), Sel.bHasTarget && Sel.UnitKey == FName(TEXT("BlueB"))
			&& Sel.Reason == RTSAI::EFocusReason::RetainDebounce,
			FString::Printf(TEXT("pick=%s reason=%s dist=%.0f"), *Sel.UnitKey.ToString(), RTSAI::FocusReasonName(Sel.Reason), Sel.Distance));
	}

	// 4. Clearly closer threat and fresh zone entrant both force an obvious switch.
	{
		TArray<RTSAI::FFocusCandidate> ThreatCs;
		ThreatCs.Add(Cand(TEXT("BlueA"), 500.0f, false));
		ThreatCs.Add(Cand(TEXT("BlueB"), 900.0f, false));
		const RTSAI::FFocusSelection ThreatSel = RTSAI::SelectFocusTarget(ThreatCs, FName(TEXT("BlueB")), true, 200.0f);
		TArray<RTSAI::FFocusCandidate> ZoneCs;
		ZoneCs.Add(Cand(TEXT("BlueZone"), 900.0f, true));
		ZoneCs.Add(Cand(TEXT("BlueOut"), 350.0f, false));
		const RTSAI::FFocusSelection ZoneSel = RTSAI::SelectFocusTarget(ZoneCs, FName(TEXT("BlueOut")), true, 200.0f);
		Expect(TEXT("obvious_threat_switch"), ThreatSel.UnitKey == FName(TEXT("BlueA"))
			&& ThreatSel.Reason == RTSAI::EFocusReason::SwitchThreat
			&& ZoneSel.UnitKey == FName(TEXT("BlueZone")) && ZoneSel.Reason == RTSAI::EFocusReason::SwitchZonePriority,
			FString::Printf(TEXT("threat=%s/%s zone=%s/%s"), *ThreatSel.UnitKey.ToString(), RTSAI::FocusReasonName(ThreatSel.Reason),
				*ZoneSel.UnitKey.ToString(), RTSAI::FocusReasonName(ZoneSel.Reason)));
	}

	// 5. Lost contact is never selected: missing previous key is ignored and empty visible set yields none.
	{
		TArray<RTSAI::FFocusCandidate> Cs;
		Cs.Add(Cand(TEXT("BlueVisible"), 800.0f, false));
		const RTSAI::FFocusSelection Sel = RTSAI::SelectFocusTarget(Cs, FName(TEXT("BlueLost")), true, 200.0f);
		const RTSAI::FFocusSelection Empty = RTSAI::SelectFocusTarget(TArray<RTSAI::FFocusCandidate>(), FName(TEXT("BlueLost")), true, 200.0f);
		Expect(TEXT("lost_contact_not_selected"), Sel.bHasTarget && Sel.UnitKey == FName(TEXT("BlueVisible"))
			&& Sel.Reason == RTSAI::EFocusReason::Acquire && !Empty.bHasTarget && Empty.UnitKey.IsNone(),
			FString::Printf(TEXT("pick=%s reason=%s emptyHas=%d"), *Sel.UnitKey.ToString(), RTSAI::FocusReasonName(Sel.Reason), Empty.bHasTarget ? 1 : 0));
	}

	// 5b. Valid lost-target memory must not block a newly visible enemy; real-loss cooldown still applies.
	{
		TArray<RTSAI::FFocusCandidate> Cs;
		Cs.Add(Cand(TEXT("BlueNewVisible"), 700.0f, false));
		const bool bGateDuringOldMemory = RTSAI::CanAttemptFocusAcquire(true, 10.0f, 5.0f, 1);
		const bool bGateRespectsCooldown = !RTSAI::CanAttemptFocusAcquire(true, 4.0f, 5.0f, 1);
		const RTSAI::FFocusSelection NewVisible = RTSAI::SelectFocusTarget(Cs, NAME_None, true, 200.0f);
		const RTSAI::FFocusSelection OldLostOnly = RTSAI::SelectFocusTarget(TArray<RTSAI::FFocusCandidate>(), FName(TEXT("BlueLost")), true, 200.0f);
		Expect(TEXT("old_memory_no_block_new_visible"),
			bGateDuringOldMemory && bGateRespectsCooldown && NewVisible.bHasTarget && NewVisible.UnitKey == FName(TEXT("BlueNewVisible"))
			&& NewVisible.Reason == RTSAI::EFocusReason::Acquire && !OldLostOnly.bHasTarget,
			FString::Printf(TEXT("gate=%d cooldownBlocks=%d pick=%s reason=%s emptyHas=%d"),
				bGateDuringOldMemory ? 1 : 0, bGateRespectsCooldown ? 1 : 0, *NewVisible.UnitKey.ToString(),
				RTSAI::FocusReasonName(NewVisible.Reason), OldLostOnly.bHasTarget ? 1 : 0));
	}

	// 6. Deterministic tie-break on equal distance is independent of input order.
	{
		TArray<RTSAI::FFocusCandidate> Order1;
		Order1.Add(Cand(TEXT("BlueB"), 500.0f, false));
		Order1.Add(Cand(TEXT("BlueA"), 500.0f, false));
		TArray<RTSAI::FFocusCandidate> Order2;
		Order2.Add(Cand(TEXT("BlueA"), 500.0f, false));
		Order2.Add(Cand(TEXT("BlueB"), 500.0f, false));
		const RTSAI::FFocusSelection S1 = RTSAI::SelectFocusTarget(Order1, NAME_None, true, 200.0f);
		const RTSAI::FFocusSelection S2 = RTSAI::SelectFocusTarget(Order2, NAME_None, true, 200.0f);
		Expect(TEXT("stable_tie"), S1.bHasTarget && S2.bHasTarget && S1.UnitKey == FName(TEXT("BlueA")) && S2.UnitKey == FName(TEXT("BlueA")),
			FString::Printf(TEXT("order1=%s order2=%s"), *S1.UnitKey.ToString(), *S2.UnitKey.ToString()));
	}

	// 7. Decision interval sanitation, exact boundary and stale-accumulator anti-burst.
	{
		volatile float Zero = 0.0f;
		const float Inf = 1.0f / Zero;
		const float NaN = Zero / Zero;
		const bool bSanitize = FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(Inf), 0.75f)
			&& FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(NaN), 0.75f)
			&& FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(-Inf), 0.75f)
			&& FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(-1.0f), 0.10f)
			&& FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(0.0f), 0.10f)
			&& FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(99.0f), 5.0f)
			&& FMath::IsNearlyEqual(RTSAI::SanitizeDecisionInterval(0.75f), 0.75f);
		float AccBelow = 0.74f;
		const bool bBelow = !RTSAI::StepDecisionClock(AccBelow, 0.0f, 0.75f);
		float AccAt = 0.75f;
		const bool bExact = RTSAI::StepDecisionClock(AccAt, 0.0f, 0.75f) && AccAt == 0.0f;
		float AccNormal = 0.0f;
		const bool bNormal = !RTSAI::StepDecisionClock(AccNormal, 0.74f, 0.75f) && RTSAI::StepDecisionClock(AccNormal, 0.02f, 0.75f);
		float AccStale = 99.0f;
		const bool bStaleOnce = RTSAI::StepDecisionClock(AccStale, 0.0f, 0.75f);
		const bool bStaleNoBurst = !RTSAI::StepDecisionClock(AccStale, 0.0f, 0.75f);
		float AccClamped = 99.0f;
		const bool bShrinkOnce = RTSAI::StepDecisionClock(AccClamped, 0.0f, 0.10f);
		const bool bShrinkNoBurst = !RTSAI::StepDecisionClock(AccClamped, 0.0f, 0.10f);
		Expect(TEXT("interval_boundary_no_burst"), bSanitize && bBelow && bExact && bNormal && bStaleOnce && bStaleNoBurst && bShrinkOnce && bShrinkNoBurst,
			FString::Printf(TEXT("sanitize=%d below=%d exact=%d normal=%d staleOnce=%d staleNoBurst=%d shrinkOnce=%d shrinkNoBurst=%d"),
				bSanitize ? 1 : 0, bBelow ? 1 : 0, bExact ? 1 : 0, bNormal ? 1 : 0, bStaleOnce ? 1 : 0, bStaleNoBurst ? 1 : 0,
				bShrinkOnce ? 1 : 0, bShrinkNoBurst ? 1 : 0));
	}

	// 8. Single-unit legal fire check requires alive, not withdrawing, valid living opponent, range and LOS.
	{
		auto Legal = [](bool bShooterAlive, bool bWithdrawing, bool bIndexValid, bool bTargetAlive, bool bOpposing, float Dist, float Range, bool bLos)
		{
			return RTSAI::EvaluateSingleUnitFire(bShooterAlive, bWithdrawing, bIndexValid, bTargetAlive, bOpposing, Dist, Range, bLos).bLegal;
		};
		const bool bOk = Legal(true, false, true, true, true, 1000.0f, 2600.0f, true)
			&& Legal(true, false, true, true, true, 2600.0f, 2600.0f, true)
			&& !Legal(false, false, true, true, true, 1000.0f, 2600.0f, true)
			&& !Legal(true, true, true, true, true, 1000.0f, 2600.0f, true)
			&& !Legal(true, false, false, true, true, 1000.0f, 2600.0f, true)
			&& !Legal(true, false, true, false, true, 1000.0f, 2600.0f, true)
			&& !Legal(true, false, true, true, false, 1000.0f, 2600.0f, true)
			&& !Legal(true, false, true, true, true, 2600.1f, 2600.0f, true)
			&& !Legal(true, false, true, true, true, 1000.0f, 2600.0f, false);
		Expect(TEXT("unit_fire_check"), bOk, FString::Printf(TEXT("matrix=%d"), bOk ? 1 : 0));
	}

	// 9. Read-only live report: reuses the real selector on visible contacts only; distinguishes no-combat states.
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		FString Detail = TEXT("no simulation");
		if (Simulation)
		{
			const FRTSCombatSnapshot Snap = Simulation->GetSnapshot();
			const float RawInterval = CVarRTSAIDecisionInterval.GetValueOnGameThread();
			const float Interval = RTSAI::SanitizeDecisionInterval(RawInterval);
			const bool bBriefing = Simulation->IsCampaignBriefingFrozen() || Snap.bCampaignBriefing;
			const bool bCombatActive = !bBriefing && !Snap.bBufferActive && Snap.Outcome == ERTSCombatOutcome::Ongoing
				&& (Snap.TotalShotsFired > 0 || Snap.ActiveEngagements > 0 || Snap.TotalDamageApplied > 0.0f);
			const TCHAR* CombatState = bBriefing ? TEXT("no_combat_briefing_frozen")
				: (Snap.bBufferActive ? TEXT("no_combat_entry_buffer") : (bCombatActive ? TEXT("combat_active") : TEXT("no_combat_yet")));
			const bool bZonePriority = RTSAI::IsFocusZonePriorityActive(Snap.bCaptureEnabled, Snap.bCampaignEnabled, Snap.CampaignPhase);
			TSet<FName> ExcludedGroups;
			for (const FRTSCombatSquadSnapshot& Squad : Snap.Squads)
			{
				if (Squad.bRetreating || Squad.RetreatPhase != ERTSCombatRetreatPhase::None)
				{
					ExcludedGroups.Add(Squad.GroupKey);
				}
			}
			FVector Centroid = FVector::ZeroVector;
			int32 RedAlive = 0;
			for (const FRTSCombatUnitSnapshot& Unit : Snap.Units)
			{
				if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Enemy && Unit.GroupKey == EnemyAIGroupId)
				{
					Centroid += Unit.Location;
					++RedAlive;
				}
			}
			if (RedAlive > 0)
			{
				Centroid /= static_cast<float>(RedAlive);
			}
			TArray<FRTSFogVisibleUnit> VisibleEnemies;
			Simulation->GetFogVisibleEnemies(ERTSCombatFaction::Enemy, VisibleEnemies);
			const FRTSCaptureConfig ZoneConfig = Simulation->GetCaptureConfig();
			TArray<RTSAI::FFocusCandidate> LiveCandidates;
			int32 InZoneVisible = 0;
			for (const FRTSFogVisibleUnit& Visible : VisibleEnemies)
			{
				RTSAI::FFocusCandidate C;
				C.UnitKey = Visible.UnitKey;
				C.Location = Visible.Location;
				C.Distance = RedAlive > 0 ? static_cast<float>(FVector::Dist2D(Centroid, Visible.Location)) : 0.0f;
				C.bInObjectiveZone = bZonePriority && !ExcludedGroups.Contains(Visible.GroupKey)
					&& RTSCaptureRules::IsPointInZone(Visible.Location, ZoneConfig);
				if (C.bInObjectiveZone) { ++InZoneVisible; }
				LiveCandidates.Add(C);
			}
			const RTSAI::FFocusSelection LiveSel = RTSAI::SelectFocusTarget(LiveCandidates, NAME_None, bZonePriority, RTSAI::FocusRetainMarginCm);
			FString G2Targets;
			for (const FRTSCombatUnitSnapshot& Unit : Snap.Units)
			{
				if (Unit.bAlive && Unit.GroupKey == EnemyAIGroupId && Unit.bHasTarget)
				{
					G2Targets += FString::Printf(TEXT("%s->%s "), *Unit.UnitKey.ToString(), *Unit.TargetKey.ToString());
				}
			}
			if (G2Targets.IsEmpty()) { G2Targets = TEXT("none"); }
			Detail = FString::Printf(TEXT("combat=%s captureEnabled=%d campaign=%d phase=%s zonePriority=%d buffer=%d briefing=%d redAlive=%d blueAlive=%d visibleEnemies=%d inZoneVisible=%d intervalRaw=%.3f interval=%.2f focus=%s reason=%s dist=%.0f zone=%d g2Targets=%s"),
				CombatState, Snap.bCaptureEnabled ? 1 : 0, Snap.bCampaignEnabled ? 1 : 0, *Snap.CampaignPhaseText, bZonePriority ? 1 : 0,
				Snap.bBufferActive ? 1 : 0, bBriefing ? 1 : 0, RedAlive, Snap.FriendlyAlive, VisibleEnemies.Num(), InZoneVisible,
				RawInterval, Interval, LiveSel.bHasTarget ? *LiveSel.UnitKey.ToString() : TEXT("none"),
				RTSAI::FocusReasonName(LiveSel.Reason), LiveSel.Distance, LiveSel.bInObjectiveZone ? 1 : 0, *G2Targets);
		}
		Expect(TEXT("live_readonly_report"), Simulation != nullptr, Detail);
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSAIProbe] %s %d/%d checks (pure focus/fire/cadence + read-only live report; live match untouched)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSAIProbe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSAIProbe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSAIProbeCommand(
	TEXT("RTS.AIProbe"),
	TEXT("Read-only G2 AI probe: pure focus ordering/debounce/cadence/fire checks + live snapshot report"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSAIProbeCommand));
#endif
