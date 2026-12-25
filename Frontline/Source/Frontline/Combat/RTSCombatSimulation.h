#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "../Selection/RTSSelectionMember.h"
#include "RTSCoverSystem.h"
#include "RTSCaptureRules.h"
#include "RTSFogOfWar.h"
#include "RTSCombatSimulation.generated.h"

class ARTSSelectionMember;
class AActor;

UENUM(BlueprintType)
enum class ERTSCombatOutcome : uint8
{
	Ongoing,
	FriendlyVictory,
	EnemyVictory,
	Draw
};

UENUM(BlueprintType)
enum class ERTSCombatEventType : uint8
{
	ScenarioStart,
	BufferStart,
	BufferEnd,
	TargetAcquired,
	FirePulse,
	EnergyDepleted,
	EnergyRecovered,
	DamageApplied,
	UnitDestroyed,
	Victory,
	Defeat,
	Draw,
	Cleanup,
	SuppressionHigh,
	SuppressionCleared,
	MoraleBroken,
	RetreatStarted,
	RetreatFailed,
	RetreatArrived,
	RetreatRecovered,
	CoverReserved,
	CoverArrived,
	CoverReleased,
	CoverInvalidated,
	EnemyAIDecision
};

UENUM(BlueprintType)
enum class ERTSCombatRetreatPhase : uint8
{
	None,
	Moving,
	RetryCooldown,
	Recovering
};

/** Read-only per-unit state for HUD or diagnostics. */
USTRUCT(BlueprintType)
struct FRTSCombatUnitSnapshot
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName UnitKey;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName GroupKey;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bAlive = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float Health = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float MaxHealth = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float Energy = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float MaxEnergy = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float EnergyCost = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float FireInterval = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float FireCooldown = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bRecharging = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bHasTarget = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName TargetKey;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bTargetOccluded = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float DistanceToTarget = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FVector Location = FVector::ZeroVector;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 ShotsFired = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float MinEnergySeen = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RechargeCycles = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float SquadSuppression = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float SquadMorale = 100.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName CoverSegmentId;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverSlotIndex = INDEX_NONE;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bHasCoverSlot = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bCoverMoving = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bInCover = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bCoverDirectionProtected = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FVector CoverSlotLocation = FVector::ZeroVector;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float CoverDamageScale = 1.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float CoverSuppressionScale = 1.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float CoverLastIncomingDamageScale = 1.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float CoverLastIncomingSuppressionScale = 1.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverProtectedHits = 0;
};

/** Read-only per-squad suppression/morale/retreat state for HUD or diagnostics. */
USTRUCT(BlueprintType)
struct FRTSCombatSquadSnapshot
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName GroupKey;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 AliveCount = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 TotalCount = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float Suppression = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float Morale = 100.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float EffectiveSpeedScale = 1.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float EffectiveFireIntervalScale = 1.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bSuppressed = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bMoraleBroken = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bRetreating = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	ERTSCombatRetreatPhase RetreatPhase = ERTSCombatRetreatPhase::None;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bAutoRetreatArmed = true;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float RetreatCooldown = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float SafeSeconds = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FVector RallyPoint = FVector::ZeroVector;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RetreatAttempts = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RetreatFailures = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float TimeSinceIncomingFire = 1000.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName CoverSegmentId;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bCoverReserved = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverReservedSlots = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverOccupiedSlots = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FVector CoverAnchorLocation = FVector::ZeroVector;
};

/** Centralized tuning for suppression, morale, recovery and retreat. */
USTRUCT(BlueprintType)
struct FRTSCombatTuning
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MaxSuppression = 100.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MaxMorale = 100.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SuppressionPerPulseHit = 16.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SuppressionPerCasualty = 22.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SuppressionHighThreshold = 50.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SuppressionClearThreshold = 25.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SuppressionRecoveryDelay = 1.5f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SuppressionRecoveryPerSecond = 12.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MinSpeedScale = 0.45f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MaxFireIntervalScale = 1.65f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MoraleLossPerPulseHit = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MoraleLossPerCasualty = 28.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MoraleRecoveryDelay = 2.5f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float MoraleRecoveryPerSecond = 8.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RetreatMoraleThreshold = 25.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RetreatMoraleRearmThreshold = 55.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SafeRecoverySeconds = 3.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float SafetyEnemyRadius = 2800.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RetreatRetryCooldown = 4.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RetreatRecoveryCooldown = 5.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RetreatSpeed = 560.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RetreatTimeoutSeconds = 25.0f;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	FVector FriendlyRallyBase = FVector(-4300.0, -3600.0, 6.0);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	FVector EnemyRallyBase = FVector(-4300.0, 1400.0, 6.0);

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="RTS|Combat")
	float RallyGroupSpacing = 900.0f;
};

/** Read-only recent combat event for HUD event feeds. */
USTRUCT(BlueprintType)
struct FRTSCombatEvent
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	double TimeSeconds = 0.0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 Sequence = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	ERTSCombatEventType Type = ERTSCombatEventType::ScenarioStart;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName SourceKey;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FName TargetKey;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float Value = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	FString Text;
};

/** Complete read-only snapshot; consumers never mutate simulation authority. */
USTRUCT(BlueprintType)
struct FRTSCombatSnapshot
{
	GENERATED_BODY()

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	ERTSCombatOutcome Outcome = ERTSCombatOutcome::Ongoing;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bPaused = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	bool bBufferActive = false;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float BufferRemaining = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float BufferDuration = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float ElapsedSeconds = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 FriendlyAlive = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 FriendlyTotal = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 EnemyAlive = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 EnemyTotal = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 TotalShotsFired = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float TotalDamageApplied = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float MinEnergyObserved = 100.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RechargeStarts = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RechargeRecoveries = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 OccludedEnemyPairs = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 ActiveEngagements = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RetreatingSquads = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 TotalRetreats = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RetreatFailures = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 RetreatRecoveries = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverReservedSlots = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverOccupiedSlots = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverMitigatedHits = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	float CoverMitigatedDamage = 0.0f;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverReservations = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverReleases = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	int32 CoverInvalidations = 0;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	TArray<FRTSCombatUnitSnapshot> Units;

	UPROPERTY(BlueprintReadOnly, Category="RTS|Combat")
	TArray<FRTSCombatSquadSnapshot> Squads;

	// P4 capture mode public snapshot fields (plain fields, readable by AI/HUD C++).
	bool bCaptureEnabled = false;
	FVector CaptureCenter = FVector::ZeroVector;
	float CaptureRadius = 0.0f;
	bool bFriendlyInCaptureZone = false;
	bool bEnemyInCaptureZone = false;
	bool bCaptureContested = false;
	ERTSCaptureOwner CaptureOwner = ERTSCaptureOwner::None;
	int32 CaptureProgressCells = 0;
	float CaptureProgressSeconds = 0.0f;
	ERTSCaptureOwner CaptureScoringSide = ERTSCaptureOwner::None;
	bool bFriendlyScoringNow = false;
	bool bEnemyScoringNow = false;
	int32 FriendlyScoreTenths = 0;
	int32 EnemyScoreTenths = 0;
	float FriendlyScore = 0.0f;
	float EnemyScore = 0.0f;
	int32 CaptureGoalScoreTenths = 300;
	float CaptureGoalScore = 30.0f;
	float MatchTimeRemaining = 0.0f;
	float MatchTimeLimit = 0.0f;
	float MatchTimeElapsed = 0.0f;
	int32 MatchTicksRemaining = 0;
	ERTSCaptureEndReason CaptureEndReason = ERTSCaptureEndReason::None;
	FString CaptureReason;
	FString CaptureStatusText;
	uint64 CaptureResolutionSerial = 0;

	// Campaign mode (RTS.Capture=2) public snapshot fields (plain fields, readable by UI/AI C++).
	bool bCampaignEnabled = false;
	ERTSCampaignPhase CampaignPhase = ERTSCampaignPhase::Briefing;
	bool bCampaignBriefing = false;
	bool bCampaignConfirmed = false;
	float CampaignDefendSeconds = 0.0f;
	float CampaignDefendGoalSeconds = 0.0f;
	int32 CampaignDefendTicks = 0;
	int32 CampaignDefendGoalTicks = 0;
	float CampaignEvacSeconds = 0.0f;
	float CampaignEvacGoalSeconds = 0.0f;
	int32 CampaignEvacTicks = 0;
	int32 CampaignEvacGoalTicks = 0;
	int32 CampaignEvacPresent = 0;
	int32 CampaignEvacRequired = 0;
	bool bCampaignEvacReady = false;
	FVector CampaignEvacCenter = FVector::ZeroVector;
	float CampaignEvacRadius = 0.0f;
	FString CampaignPhaseText;
	FString CampaignStatusText;
	int32 CampaignMatchTicksProcessed = 0;
	float CampaignMatchSeconds = 0.0f;
	float CampaignMatchRemainingSeconds = 0.0f;
};

/** P6 building garrison request rejection reasons (plain C++; no reflection). */
enum class ERTSGarrisonRequestResult : uint8
{
	Ok,
	Disabled,
	Unavailable,
	Paused,
	Briefing,
	Terminal,
	NotFriendly,
	Retreating,
	Empty,
	OccupiedByOther,
	AlreadyInside,
	InvalidDestination
};

/** P6 door-gated order wait state for C (cover) and R (retreat); plain C++, no reflection. */
enum class ERTSDoorWaitType : uint8
{
	None,
	Cover,
	Retreat
};

/** Pure capture state for the B outpost building (shared by live update and RTS.GarrisonProbe). */
struct FRTSGarrisonCaptureState
{
	ERTSCaptureOwner Owner = ERTSCaptureOwner::None;
	ERTSCaptureOwner CapturingSide = ERTSCaptureOwner::None;
	float ProgressSeconds = 0.0f;
	bool bFriendlyPresent = false;
	bool bEnemyPresent = false;
	bool bContested = false;
};

/** Read-only per-slot view for HUD. Enemy reservation identity is never exposed. */
struct FRTSGarrisonSlotSnapshot
{
	int32 SlotIndex = INDEX_NONE;
	FVector Location = FVector::ZeroVector;
	bool bReserved = false;
	bool bReservedByFriendly = false;
	bool bReservedByEnemy = false;
	FName ReservedGroup = NAME_None;
	FName UnitKey = NAME_None;
	bool bUnitArrived = false;
	bool bProtected = false;
};

/** Read-only building garrison snapshot for HUD; never contains hidden enemy unit identities or coordinates. */
struct FRTSGarrisonSnapshot
{
	bool bEnabled = false;
	bool bFrozen = false;
	bool bEntering = false;
	bool bGarrisoned = false;
	FVector Center = FVector::ZeroVector;
	float HalfWidth = 0.0f;
	float HalfHeight = 0.0f;
	FVector ExitLocation = FVector::ZeroVector;
	int32 Capacity = 0;
	int32 ReservedCount = 0;
	int32 ArrivedCount = 0;
	float CaptureGoalSeconds = 3.0f;
	ERTSCaptureOwner Owner = ERTSCaptureOwner::None;
	ERTSCaptureOwner CapturingSide = ERTSCaptureOwner::None;
	float CaptureProgressSeconds = 0.0f;
	bool bFriendlyPresent = false;
	bool bEnemyPresent = false;
	bool bContested = false;
	bool bReserved = false;
	FName ReservedGroup = NAME_None;
	bool bReservedByEnemy = false;
	TArray<FVector> SlotLocations;
	TArray<FRTSGarrisonSlotSnapshot> Slots;
};

/** P7 supply / replacement / reinforcement request rejection reasons (plain C++, no reflection). */
enum class ERTSSupplyRequestResult : uint8
{
	Ok,
	Disabled,
	Paused,
	Briefing,
	Buffer,
	Terminal,
	NotHoldingB,
	Contested,
	InsufficientFunds,
	InvalidGroup,
	NotFriendlyGroup,
	NoMembers,
	RosterFull,
	GroupBusy,
	NotInAssemblyArea,
	ReinforcementUsed,
	SpawnBlocked
};

/** Read-only per-group supply view; roster cap is the fixed establishment (never inflated by replacements). */
struct FRTSSupplyGroupSnapshot
{
	FName GroupKey = NAME_None;
	int32 AliveCount = 0;
	int32 RosterCap = 0;
	int32 ReplacementsMade = 0;
	bool bPresent = false;
	FVector Centroid = FVector::ZeroVector;
	float ExitDistance = 0.0f;
	bool bInAssemblyArea = false;
	bool bReplacementEligible = false;
};

/** Read-only P7 supply snapshot for HUD/AI; never contains hidden enemy identities or coordinates. */
struct FRTSSupplySnapshot
{
	bool bEnabled = false;
	bool bFrozen = false;
	bool bFriendlyHoldsB = false;
	bool bContested = false;
	ERTSCaptureOwner BOwner = ERTSCaptureOwner::None;
	int32 Balance = 0;
	int32 InitialBalance = 10;
	int32 MaxBalance = 100;
	int32 IncomePerSecond = 2;
	float IncomeAccumulator = 0.0f;
	int32 ReplacementCost = 10;
	int32 ReinforcementCost = 30;
	int32 ReplacementUnits = 1;
	int32 ReinforcementUnits = 3;
	bool bReinforcementUsed = false;
	bool bIncomeEligible = false;
	bool bIncomeActive = false;
	float AssemblyRadius = 1500.0f;
	FVector ExitLocation = FVector::ZeroVector;
	FName ReinforcementGroupKey = NAME_None;
	int32 FriendlyAlive = 0;
	int32 TotalIncomeEarned = 0;
	int32 TotalReplacements = 0;
	int32 TotalReinforcements = 0;
	TArray<FRTSSupplyGroupSnapshot> Groups;
};

/** P7 supply production stop reason for HUD; coarse only, never exposes enemy identities/counts/positions. */
enum class ERTSSupplyProductionStopReason : uint8
{
	None,
	Disabled,
	Frozen,
	NotHoldingB,
	Contested,
	AtCap
};

/** P7 group state that blocks replacement, for HUD display. */
enum class ERTSSupplyGroupBusyReason : uint8
{
	None,
	Unregistered,
	TerminalLocked,
	Retreating,
	WaitingDoor,
	Garrisoned,
	Moving,
	QueuePending,
	TemporaryPause,
	Holding
};

/** Read-only P7 supply prediction status for HUD; never mutates state and never checks spawn collision. */
struct FRTSSupplyRequestStatus
{
	bool bBusy = false;
	bool bGarrisoned = false;
	bool bWaitingDoor = false;
	bool bRetreating = false;
	bool bInAssemblyArea = false;
	bool bIncomeActive = false;
	ERTSSupplyGroupBusyReason BusyReason = ERTSSupplyGroupBusyReason::None;
	ERTSSupplyProductionStopReason ProductionStopReason = ERTSSupplyProductionStopReason::None;
	int32 Cost = 0;
	int32 Balance = 0;
	int32 AliveCount = 0;
	int32 RosterCap = 0;
	FString Notice;
};

/** Read-only P9 G2 infantry -> G7 armored support coordination snapshot (plain C++; no reflection; never exposes hidden unit data). */
struct FRTSP9CoordSnapshot
{
	bool bEnabled = false;
	bool bRequestActive = false;
	bool bAccepted = false;
	FName RequestedTargetKey = NAME_None;
	FName AcceptedTargetKey = NAME_None;
	FName RequestedReason = NAME_None;
	FName LastReleaseReason = NAME_None;
	float LastRequestTime = -1.0f;
	float LastAcceptTime = -1.0f;
	float LastReleaseTime = -1.0f;
	float AcceptedSinceTime = -1.0f;
	int32 RequestCount = 0;
	int32 RepeatSuppressedCount = 0;
	int32 AcceptCount = 0;
	int32 AcceptRejectDebounceCount = 0;
	int32 SwitchCount = 0;
	int32 ReleaseCount = 0;
	int32 InvalidRejects = 0;
	int32 OutOfRangeRejects = 0;
	int32 NoLosRejects = 0;
	int32 FogRejects = 0;
	int32 G2RetreatReleases = 0;
	int32 VehicleLostReleases = 0;
	int32 TargetLostReleases = 0;
	int32 OtherReleases = 0;
	int32 G2InfantryAlive = 0;
	int32 G7TrustedAlive = 0;
	bool bG2Retreating = false;
	bool bG7Retreating = false;
	bool bTargetVisibleToG2 = false;
	bool bG2LocalSight = false;
	bool bTargetVisibleToG7 = false;
	bool bTargetInRange = false;
	bool bTargetLineOfSight = false;
	float TargetDistanceToG7 = 0.0f;
	bool bCoordinatedSelectionActive = false;
	FName CoordinatedShooterKey = NAME_None;
	int32 G2NoAuthReleases = 0;
	int32 SupportFireAttempts = 0;
	int32 SupportShots = 0;
	int32 SupportHits = 0;
	float SupportDamageApplied = 0.0f;
	int32 SupportKills = 0;
	FName LastFireTargetKey = NAME_None;
	float LastFireTime = -1.0f;
	float LastFireDamage = 0.0f;
};

// P9 destination failure exclusion (real NoPath neighborhood cooldown); plain C++, shared by live dispatch and probe.
struct FP9SquadFailureRecord
{
	FVector Location = FVector::ZeroVector;
	float ExpiryTime = 0.0f;
};

/**
 * Original fictional energy-pulse combat authority.
 * All damage flows through one entry point; actors are referenced weakly and cleaned safely.
 * Tick is gameplay-time only: UWorld pause stops it (and an explicit guard freezes state).
 */
UCLASS()
class FRONTLINE_API URTSCombatSimulation : public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	void RegisterCombatUnit(ARTSSelectionMember& Actor, FName UnitKey, FName GroupKey, ERTSCombatFaction Faction);
	void StartCombat(float EntryBufferSeconds);
	// Clears all round-level state so the GameMode can respawn units and call StartCombat for a new round (resamples RTS.Capture).
	void ResetCombatForNextRound();
	void SetCaptureConfig(const FRTSCaptureConfig& InConfig) { CaptureConfig = InConfig; }
	const FRTSCaptureConfig& GetCaptureConfig() const { return CaptureConfig; }
	void SetCampaignConfig(const FRTSCampaignConfig& InConfig) { CampaignConfig = InConfig; }
	const FRTSCampaignConfig& GetCampaignConfig() const { return CampaignConfig; }
	bool IsCaptureModeEnabled() const { return bCaptureEnabled; }
	bool IsCampaignModeEnabled() const { return bCampaignEnabled; }
	bool IsBriefingActive() const { return bBriefingActive; }
	/** True while the campaign briefing awaits confirmation: clock, AI, combat, movement and new orders stay frozen. */
	bool IsCampaignBriefingFrozen() const { return bCampaignEnabled && bBriefingActive && Outcome == ERTSCombatOutcome::Ongoing; }
	/** Public briefing confirmation hook (next step binds Enter). Starts the original 3s buffer, then the 180s match clock. */
	UFUNCTION(BlueprintCallable, Category="RTS|Campaign")
	bool ConfirmBriefing();

	bool IsScenarioStarted() const { return bScenarioStarted; }
	ERTSCombatOutcome GetOutcome() const { return Outcome; }
	ERTSCaptureEndReason GetCaptureEndReason() const { return CaptureEndReason; }
	const FString& GetCaptureReason() const { return CaptureReason; }
	FRTSCombatSnapshot GetSnapshot() const;
	/** P9 read-only coordination snapshot for HUD/diagnostics/RTS.P9Probe; never mutates or exposes hidden units. */
	FRTSP9CoordSnapshot GetP9CoordSnapshot() const;
	// Read-only unit/squad queries for movement orders and HUD controllers; never mutate simulation state.
	bool GetUnitInfo(FName UnitKey, ERTSCombatFaction& OutFaction, FName& OutGroupKey, bool& bOutAlive, FVector& OutLocation) const;
	bool GetGroupFaction(FName GroupKey, ERTSCombatFaction& OutFaction) const;
	bool IsSquadEngaged(FName GroupKey) const;
	const TArray<FRTSCombatEvent>& GetRecentEvents() const { return RecentEvents; }
	const FRTSCombatTuning& GetTuning() const { return Tuning; }
	void SetTuning(const FRTSCombatTuning& InTuning) { Tuning = InTuning; }

	// Shared manual/auto retreat entry. R key binds to ManualRetreat(GroupKey) or ManualRetreatAll().
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	bool ManualRetreat(FName GroupKey);
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	int32 ManualRetreatAll();
	bool IsSquadRetreating(FName GroupKey) const;
	// Next-step mitigation hook: scaled damage + scaled suppression/morale pressure on the target squad.
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	float ApplyIncomingDamage(FName TargetUnitKey, float RawAmount, FName SourceKey, float DamageMultiplier = 1.0f, float SuppressionMultiplier = 1.0f);

	// Cover entry (C key binds here): auto-picks a free cover segment/slot, reserves it per group and moves members in.
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	bool TakeCover(FName GroupKey, FName PreferredSegmentId = NAME_None);
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	int32 TakeCoverAll();
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	bool ReleaseCover(FName GroupKey);
	UFUNCTION(BlueprintCallable, Category="RTS|Combat")
	bool SetCoverSegmentEnabled(FName SegmentId, bool bEnabled);
	bool IsUnitInCover(FName UnitKey) const;

	// --- P6 building garrison backend (Test_Combat campaign mode 2 only; plain C++, no replication) ---
	bool IsGarrisonEnabled() const;
	/** B-key entry: toggle enter/cancel-enter/leave for one friendly group. Multi-select rejection belongs to the controller. */
	bool ToggleGarrison(FName GroupKey, FString& OutNotice);
	/** HUD read-only snapshot; no hidden enemy positions/identities are exposed. */
	FRTSGarrisonSnapshot GetGarrisonSnapshot() const;
	ERTSGarrisonRequestResult ValidateGarrisonEnterOrder(FName GroupKey, const FVector& Destination) const;
	bool BeginGarrisonEnter(FName GroupKey);
	bool ReserveGarrisonSlots(FName GroupKey, const TArray<FName>& MemberKeys, TArray<FVector>& OutSlotLocations);
	void NotifyGarrisonEnterArrived(FName GroupKey);
	void NotifyGarrisonEnterFailed(FName GroupKey);
	void NotifyGarrisonExternalOrder(FName GroupKey);
	bool IsGroupGarrisonActive(FName GroupKey) const;
	FVector GetGarrisonCenter() const;
	const TArray<FVector>& GetGarrisonSlotLocations() const;

	// --- P6 exterior outpost automatic west door (Test_Combat campaign mode 2 only; plain C++, weak actor) ---
	bool IsCampaignOutpostDoorActive() const;
	FVector GetCampaignOutpostDoorLocation() const;
	float GetCampaignOutpostDoorHalfClear() const;
	bool IsPointInsideCampaignOutpost(const FVector& Point) const;
	/** Renew the open request (must be called every tick while an order needs the door; expires automatically when not renewed). */
	void RequestCampaignOutpostDoor(FName Requester);
	bool IsCampaignOutpostDoorFullyOpen() const;
	float GetCampaignOutpostDoorAlpha() const;
	/** Which door-gated order (Cover / Retreat) for this group is currently waiting for the door to open. */
	ERTSDoorWaitType GetGroupDoorWaitType(FName GroupKey) const;

	// --- P7 supply / replacement / reinforcement backend (Test_Combat campaign mode 2 only; plain C++, no reflection) ---
	/** N key: add 1 member (cost 10) to P02_Combat_G1/G3 (cap 6) or P02_Combat_G4 (cap 3) when B is held safely and the group is idle outside near the west exit. */
	bool RequestReplacement(FName GroupKey, FString& OutNotice);
	/** V key: one-time call-up of independent 3-member friendly group P02_Combat_G4 (cost 30) in the west staging area. */
	bool RequestReinforcement(FString& OutNotice);
	/** Read-only supply resource / request snapshot for HUD and diagnostics. */
	FRTSSupplySnapshot GetSupplySnapshot() const;
	/** HUD read-only prediction sharing the real EvaluateRequest/validation path; does not deduct, mutate or test spawn collision. */
	ERTSSupplyRequestResult EvaluateSupplyRequestFromSnapshot(const FRTSSupplySnapshot& Snapshot, FName GroupKey, bool bReinforcement, FRTSSupplyRequestStatus* OutStatus = nullptr) const;
	ERTSSupplyRequestResult EvaluateSupplyReplacementFromSnapshot(const FRTSSupplySnapshot& Snapshot, FName GroupKey, FRTSSupplyRequestStatus* OutStatus = nullptr) const;
	ERTSSupplyRequestResult EvaluateSupplyReinforcementFromSnapshot(const FRTSSupplySnapshot& Snapshot, FRTSSupplyRequestStatus* OutStatus = nullptr) const;
	/** Coarse B production stop reason derived from the current snapshot; never exposes enemy details. */
	ERTSSupplyProductionStopReason GetSupplyProductionStopReason(const FRTSSupplySnapshot& Snapshot) const;

	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override { RETURN_QUICK_DECLARE_CYCLE_STAT(URTSCombatSimulation, STATGROUP_Tickables); }
	virtual void Deinitialize() override;

	// --- P5 Fog of War read-only public API (Test_Combat only; plain C++, no replication) ---
	const FRTSFogGridInfo& GetFogGridInfo() const;
	bool IsFogOfWarActive() const;
	bool IsFogFrozen() const;
	uint32 GetFogRefreshSerial() const;
	double GetFogLastRefreshTime() const;
	bool WorldToFogCell(const FVector& WorldLocation, FIntPoint& OutCell) const;
	FVector GetFogCellCenter(int32 CellX, int32 CellY) const;
	ERTSFogCellState GetFogCellState(ERTSCombatFaction Viewer, int32 CellX, int32 CellY) const;
	bool IsFogCellObstacle(int32 CellX, int32 CellY) const;
	uint16 GetFogCellWallHeightCm(int32 CellX, int32 CellY) const;
	int32 GetFogObstacleCellCount() const;
	int32 GetFogVisibleCellCount(ERTSCombatFaction Viewer) const;
	int32 GetFogExploredCellCount(ERTSCombatFaction Viewer) const;
	int32 GetFogUnknownCellCount(ERTSCombatFaction Viewer) const;
	const TArray<uint8>& GetFogCellStateArray(ERTSCombatFaction Viewer) const;
	const TArray<uint16>& GetFogWallHeightArray() const;
	/** Publish exact contacts after a squad movement batch; terrain uses its own slower clock. */
	void SyncFogContacts();
	/** Exact shared unit visibility: alive, same/opposing rules, true distance + real WorldStatic line of sight. */
	bool VisibleTo(ERTSCombatFaction Viewer, FName UnitKey) const;
	bool GetFogVisibleEnemies(ERTSCombatFaction Viewer, TArray<FRTSFogVisibleUnit>& OutUnits) const;
	bool GetFogLastSeen(ERTSCombatFaction Viewer, FName UnitKey, FRTSFogMemoryEntry& OutEntry) const;
	int32 GetFogMemoryList(ERTSCombatFaction Viewer, TArray<FRTSFogMemoryEntry>& OutEntries) const;

protected:
	virtual bool DoesSupportWorldType(EWorldType::Type WorldType) const override;

private:
	struct FSquadState
	{
		FName GroupKey;
		ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
		float Suppression = 0.0f;
		float Morale = 100.0f;
		float LastIncomingTime = -10000.0f;
		float LastAppliedSpeedScale = -1.0f;
		bool bHighSuppressionNotified = false;
		bool bMoraleBrokenNotified = false;
		bool bAutoRetreatArmed = true;
		bool bRetreating = false;
		bool bManualRetreat = false;
		bool bRetreatDoorPending = false;
		ERTSCombatRetreatPhase RetreatPhase = ERTSCombatRetreatPhase::None;
		float RetreatCooldown = 0.0f;
		float SafeSeconds = 0.0f;
		FVector RallyPoint = FVector::ZeroVector;
		uint64 RetreatOrderSequence = 0;
		int32 RetreatAttempts = 0;
		int32 RetreatFailures = 0;
	};

	struct FEnemyAIState
	{
		float DecisionAccumulator = 0.0f;
		bool bHasTargetMemory = false;
		FName TargetKey;
		FVector TargetLocation = FVector::ZeroVector;
		float TargetMemoryUntil = -1.0f;
		float TargetLastSeenTime = -10000.0f;
		float TargetCooldownUntil = 0.0f;
		uint64 TrackedOrderSequence = 0;
		uint8 TrackedOrderKind = 0; // 0 none, 1 Move, 2 AttackMove
		FVector TrackedOrderDestination = FVector::ZeroVector;
		FVector TrackedOrderStartCentroid = FVector::ZeroVector;
		float TrackedOrderIssuedTime = -10000.0f;
		float NextOrderAllowedTime = 0.0f;
		int32 OrderCounter = 0;
		bool bCoverApproach = false;
		FName CoverApproachSegment;
		FVector CoverApproachDestination = FVector::ZeroVector;
		float CoverApproachStartTime = 0.0f;
		bool bCoverOccupying = false;
		float CoverCooldownUntil = 0.0f;
		float CoverHoldUntil = -1.0f;
		int32 LastLoggedCoverOccupied = 0;
		bool bWasRetreating = false;
	};

	struct FUnit
	{
		FName UnitKey;
		FName GroupKey;
		ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
		TWeakObjectPtr<ARTSSelectionMember> Actor;
		FVector LastLocation = FVector::ZeroVector;
		float Health = 0.0f;
		float MaxHealth = 0.0f;
		float Energy = 0.0f;
		float MaxEnergy = 0.0f;
		float FireCooldown = 0.0f;
		bool bAlive = true;
		bool bRecharging = false;
		bool bTargetOccluded = false;
		int32 TargetIndex = INDEX_NONE;
		bool bP9SelectedTarget = false;
		FName OccludedThreatKey;
		int32 ShotsFired = 0;
		int32 RechargeCycles = 0;
		float MinEnergySeen = 0.0f;
		FName CoverSegmentId;
		int32 CoverSlotIndex = INDEX_NONE;
		FVector CoverSlotLocation = FVector::ZeroVector;
		TArray<FVector> CoverPath;
		int32 CoverWaypoint = 0;
		bool bCoverMoving = false;
		bool bCoverArrived = false;
		float CoverStuckSeconds = 0.0f;
		float CoverLastIncomingDamageScale = 1.0f;
		float CoverLastIncomingSuppressionScale = 1.0f;
		int32 CoverProtectedHits = 0;
	};

	struct FGarrisonCoverWait
	{
		FName PreferredSegmentId = NAME_None;
		uint64 LeaveSequence = 0;
	};

	struct FGarrisonState
	{
		bool bEnabled = false;
		FVector Center = FVector::ZeroVector;
		float HalfWidth = 0.0f;
		float HalfHeight = 0.0f;
		FVector ExitLocation = FVector::ZeroVector;
		TArray<FVector> SlotLocations;
		FName ReservedGroup = NAME_None;
		bool bEntering = false;
		bool bGarrisoned = false;
		TArray<FName> SlotUnitKeys;
		TMap<FName, int32> UnitSlotIndex;
		TSet<FName> ArrivedUnits;
		ERTSCaptureOwner Owner = ERTSCaptureOwner::None;
		ERTSCaptureOwner CapturingSide = ERTSCaptureOwner::None;
		float CaptureProgressSeconds = 0.0f;
		bool bFriendlyPresent = false;
		bool bEnemyPresent = false;
		bool bContested = false;
		// P6 automatic west door state (per-match plain state; world decor actor held weakly).
		TWeakObjectPtr<AActor> DoorActor;
		float DoorAlpha = 0.0f;
		float DoorClock = 0.0f;
		float DoorHoldSeconds = 0.0f;
		float DoorLastFogAlpha = -1.0f;
		uint8 DoorPhase = 0;
		bool bDoorFogSynced = false;
		TMap<FName, float> DoorRequests;
		// Pending indoor C orders: group -> preserved preferred segment + tracked leave Move sequence.
		TMap<FName, FGarrisonCoverWait> DoorCoverWait;
		TMap<FName, FVector> DoorUnitPrevLocations;
		int32 DoorCrossingsIn = 0;
		int32 DoorCrossingsOut = 0;
	};

	struct FSupplyState
	{
		bool bEnabled = false;
		int32 Balance = 10;
		double IncomeAccumulator = 0.0;
		int32 TotalIncomeEarned = 0;
		bool bReinforcementUsed = false;
		int32 TotalReplacements = 0;
		int32 TotalReinforcements = 0;
		TMap<FName, int32> ReplacementCounts;
		float IncomeLogTimer = 0.0f;
		int32 IncomeLogBaseBalance = 10;
		bool bWasIncomeEligible = false;
		bool bCapIncomeLogged = false;
	};

	void EmitEvent(ERTSCombatEventType Type, FName SourceKey, FName TargetKey, float Value, const FString& Text);
	FVector GetUnitAnchor(int32 UnitIndex) const;
	bool HasLineOfSight(const FVector& From, const FVector& To, const AActor* IgnoreA, const AActor* IgnoreB) const;
	bool HasLineOfSightBetween(int32 FromIndex, int32 ToIndex) const;
	void PruneInvalidUnits();
	void RefreshOcclusionAndTargets(bool bAllowAcquire);
	void FirePulse(int32 AttackerIndex, int32 TargetIndex);
	// Unified damage entry: every hit, pulse or future source resolves health and squad pressure here.
	float ApplyDamage(int32 TargetIndex, float Amount, int32 SourceIndex, float SuppressionMultiplier = 1.0f);
	void KillUnit(int32 UnitIndex, int32 SourceIndex);
	void UpdateOutcome();
	void UpdateCaptureAndOutcome(double EffectiveMatchDeltaSeconds);
	void UpdateCampaignAndOutcome(double EffectiveMatchDeltaSeconds);
	int32 CountEvacEligibleFriendlies() const;
	void ApplyTerminalOutcome(ERTSCombatOutcome NewOutcome, ERTSCaptureEndReason Reason, const FString& ReasonText);
	void SampleCapturePresence(bool& bOutFriendlyPresent, bool& bOutEnemyPresent) const;
	bool IsSquadExcludedFromCapture(FName GroupKey) const;
	void ResetCaptureStateForScenario();
	FSquadState* FindSquad(FName GroupKey);
	const FSquadState* FindSquad(FName GroupKey) const;
	FSquadState& EnsureSquad(FName GroupKey, ERTSCombatFaction Faction);
	int32 FindUnitIndexByKey(FName UnitKey) const;
	int32 CountAliveInSquad(FName GroupKey) const;
	// P8 helpers: role lookup from the registered actor, infantry-only establishment and vehicle turret tracking.
	bool IsArmoredVehicleUnit(const FUnit& Unit) const;
	bool IsAntiArmorUnit(const FUnit& Unit) const;
	int32 CountAliveInfantry(ERTSCombatFaction Faction) const;
	int32 CountAliveInfantryInGroup(FName GroupKey) const;
	void UpdateVehicleTurrets();
	void HandleSquadCasualty(FName GroupKey);
	void UpdateSquadStates(float Dt);
	void UpdateEnemyAI(float Dt, bool bAllowAcquire);
	// P9 G2 infantry request -> G7 armored support helpers (Test_Combat only; plain C++, no reflection).
	struct FP9CoordState
	{
		bool bRequestActive = false;
		bool bAccepted = false;
		FName RequestedTargetKey = NAME_None;
		FName AcceptedTargetKey = NAME_None;
		FName RequestedReason = NAME_None;
		FName LastReleaseReason = NAME_None;
		float LastRequestTime = -1.0f;
		float LastAcceptTime = -1.0f;
		float LastReleaseTime = -1.0f;
		float AcceptedSinceTime = -1.0f;
		float LastPublishTime = -1.0f;
		int32 RequestCount = 0;
		int32 RepeatSuppressedCount = 0;
		int32 AcceptCount = 0;
		int32 AcceptRejectDebounceCount = 0;
		int32 SwitchCount = 0;
		int32 ReleaseCount = 0;
		int32 InvalidRejects = 0;
		int32 OutOfRangeRejects = 0;
		int32 NoLosRejects = 0;
		int32 FogRejects = 0;
		int32 G2RetreatReleases = 0;
		int32 VehicleLostReleases = 0;
		int32 TargetLostReleases = 0;
		int32 OtherReleases = 0;
		int32 G2NoAuthReleases = 0;
		int32 AppliedShooterIndex = INDEX_NONE;
		FName AppliedTargetKey = NAME_None;
		uint64 LastRejectRequestSerial = 0;
		uint64 RequestSerial = 0;
		int32 SupportFireAttempts = 0;
		int32 SupportShots = 0;
		int32 SupportHits = 0;
		float SupportDamageApplied = 0.0f;
		int32 SupportKills = 0;
		FName LastFireTargetKey = NAME_None;
		float LastFireTime = -1.0f;
		float LastFireDamage = 0.0f;
	};
	// P9 autonomous tactics state: one shared scheduler, per-group mission/debounce/order state (plain C++, no reflection).
	struct FP9SquadDispatchState
	{
		FName GroupKey = NAME_None;
		bool bLostLogged = false;
		bool bRetreatLogged = false;
		int32 InitialAlive = 0;
		bool bHasDecision = false;
		uint8 Role = 0; // 0 standby, 1 hold, 2 support, 3 flank
		int32 FlankSide = 0;
		FName DecisionReason = NAME_None;
		FVector DesiredDestination = FVector::ZeroVector;
		FVector ClaimedDestination = FVector::ZeroVector;
		float CurrentScore = 0.0f;
		float LastDecisionTime = -1000.0f;
		float LastRoleChangeTime = -1000.0f;
		int32 ReassignCount = 0;
		bool bArrivedAtMission = false;
		uint64 TrackedOrderSequence = 0;
		uint64 LastForeignOrderSequence = 0;
		uint8 TrackedRole = 0;
		FVector TrackedDestination = FVector::ZeroVector;
		FVector TrackedDesired = FVector::ZeroVector;
		uint8 LastRejectResult = 255;
		int32 AcceptCount = 0;
		int32 FailCount = 0;
		float NextActionTime = 0.0f;
		float NextProgressLogTime = 0.0f;
		FVector LastProgressCentroid = FVector::ZeroVector;
		TArray<FName> SeenByPlayerUnits;
		bool bClaimActive = false;
		bool bRouteInvalid = false;
		bool bNeedsReevaluation = false;
		bool bTrackedIntermediate = false;
		int32 ConsecutiveFailures = 0;
		float ForcedStandbyUntil = 0.0f;
		TArray<FP9SquadFailureRecord> DestinationFailures;
	};
	bool IsP9CoordEnabled() const;
	void ResetP9State();
	void P9Release(FName Reason, bool bLog);
	bool EvaluateP9TargetForG7(FName TargetKey, int32* OutShooterIndex, uint8* OutEligibility, float* OutDistance) const;
	bool IsP9TargetVisibleToActiveG2(int32 TargetIdx) const;
	void P9ClearAppliedSelection();
	void UpdateP9G2Publish(float Now, const FEnemyAIState& AI, const FVector& Centroid, bool bAllowAcquire);
	void UpdateP9Acceptance(bool bAllowAcquire);
	void ApplyP9ToTrustedG7Unit(int32 UnitIndex);
	void UpdateP9SquadDispatch(float Dt, bool bAllowAcquire);
	int32 CountAliveArmoredVehiclesInGroup(FName GroupKey) const;
	void EmitEnemyAIEvent(FName GroupKey, FName TargetKey, float Value, const FString& Text);
	void StopEnemyAIMovement(const TCHAR* Reason);
	bool ComputeEnemyRallyPoint(const FSquadState& Squad, FVector& OutRally) const;
	bool FindEnemyMoveDestination(const FVector& Desired, const FVector& Centroid, int32 AliveCount,
		const TArray<FVector>& AvoidLocations, float AvoidRadius, FVector& OutDestination) const;
	bool FindP9MoveDestination(FName GroupKey, const FVector& Desired, const FVector& Centroid, int32 AliveCount,
		const TArray<FVector>& AvoidLocations, float AvoidRadius,
		const TArray<FP9SquadFailureRecord>& FailureRecords, float FailureRadius,
		int32 PathCheckBudget, FVector& OutDestination, bool& bOutIntermediate, int32& OutPathChecks) const;
	void ApplySquadMovementScale(FSquadState& Squad);
	float GetSquadFireIntervalScale(FName GroupKey) const;
	bool IsSquadSafeNow(const FSquadState& Squad) const;
	bool ComputeRallyPoint(const FSquadState& Squad, FVector& OutRally) const;
	bool BeginRetreatAttempt(FSquadState& Squad, bool bManual);
	void ClearTerminalRetreatState();

	void InitializeCoverSegments();
	void EnsureCoverSegments();
	bool AssignCoverForGroup(FName GroupKey, FName PreferredSegmentId);
	bool AssignCoverForGroupInternal(FName GroupKey, FName PreferredSegmentId, bool bAllowEnemyAI);
	void UpdateCoverStates(float Dt);
	bool MoveUnitTowardCover(int32 UnitIndex, float Dt);
	void ReleaseUnitCover(int32 UnitIndex, const FString& Reason);
	void ReleaseGroupCover(FName GroupKey, const FString& Reason);
	void InvalidateCoverSegment(int32 SegmentIndex, const FString& Reason);
	void ComputeCoverProtection(const FUnit& Target, const FVector& TargetLocation, int32 SourceIndex,
		float& OutDamageScale, float& OutSuppressionScale, bool& bOutProtected) const;
	bool IsUnitInCoverNow(const FUnit& Unit) const;
	int32 CountCoverOccupiedForGroup(FName GroupKey) const;
	FString GetCoverSegmentOfGroup(FName GroupKey) const;
	FVector GetCoverAnchorOfGroup(FName GroupKey) const;
	int32 FindNearestAliveEnemyIndex(int32 UnitIndex) const;

	void InitializeGarrisonForScenario();
	void ResetGarrisonState();
	void UpdateGarrisonStates(float Dt);
	void ReleaseGarrisonGroup(FName GroupKey, const TCHAR* Reason);
	void ReleaseGarrisonForTerminal();
	void OnGarrisonUnitRemoved(FName UnitKey, const TCHAR* Reason);
	void DetachGarrisonUnit(FName UnitKey);
	bool IsGarrisonUnitAtSlotNow(FName UnitKey, int32 SlotIndex) const;
	bool IsUnitGarrisonProtectedNow(const FUnit& Unit) const;
	int32 CountGarrisonArrived() const;

	void InitializeSupplyForScenario();
	void ResetSupplyState();
	void UpdateSupplyState(double DeltaSeconds);
	bool IsSupplyFrozen() const;
	bool IsBControlledSafely() const;
	int32 GetSupplyFriendlyAliveCount() const;
	bool ComputeGroupAliveCentroid(FName GroupKey, int32& OutAliveCount, FVector& OutCentroid) const;
	bool IsGroupBusyForSupply(FName GroupKey) const;
	bool IsGroupInSupplyAssemblyArea(FName GroupKey, int32& OutAliveCount, FVector& OutCentroid, float& OutExitDistance) const;
	bool ValidateSupplySpawnBatch(int32 Count, TArray<FVector>& OutLocations, const FVector& ExitLocation) const;
	bool SpawnSupplyMembers(FName GroupKey, int32 Count, int32 Cost, const TCHAR* Kind, FString& OutNotice);
	void LogSupplyEvent(const TCHAR* Kind, const TCHAR* Result, FName GroupKey, int32 Before, int32 After, int32 AliveCount, const FString& Detail) const;

	void UpdateCampaignOutpostDoor(float DeltaTime, bool bAdvance);
	void SyncCampaignOutpostFog();
	bool HasAliveMemberInsideCampaignOutpost(FName GroupKey) const;
	bool HasOtherAliveMemberInsideCampaignOutpost(FName GroupKey) const;
	void CancelCoverDoorWait(FName GroupKey, const TCHAR* Reason);
	void CancelRetreatDoorWait(FSquadState& Squad, const TCHAR* Reason);
	void CancelGroupDoorWaits(FName GroupKey, const TCHAR* Reason);

	void ResetFogState();
	void InitializeFogForScenario();
	void RefreshFog(double NowSeconds);
	void UpdateFogMemoryForFaction(uint8 ViewerSide, double NowSeconds);
	bool ComputeUnitVisibleTo(ERTSCombatFaction Viewer, int32 TargetIndex) const;
	bool IsTestCombatMap() const;
	static int32 FogFactionSide(ERTSCombatFaction Faction);

	TArray<FUnit> Units;
	TMap<FName, FSquadState> Squads;
	TMap<FName, FEnemyAIState> EnemyAIStates;
	FRTSCombatTuning Tuning;
	TArray<FRTSCombatEvent> RecentEvents;
	ERTSCombatOutcome Outcome = ERTSCombatOutcome::Ongoing;
	FRTSCaptureConfig CaptureConfig;
	FRTSCaptureState CaptureState;
	FRTSCampaignConfig CampaignConfig;
	FRTSCampaignState CampaignState;
	bool bCaptureEnabled = false;
	bool bCampaignEnabled = false;
	bool bBriefingActive = false;
	ERTSCaptureEndReason CaptureEndReason = ERTSCaptureEndReason::None;
	FString CaptureReason;
	uint64 CaptureResolutionSerial = 0;
	bool bScenarioStarted = false;
	bool bBufferActive = false;
	float BufferRemaining = 0.0f;
	float BufferDuration = 0.0f;
	float ElapsedSeconds = 0.0f;
	int32 EventSequence = 0;
	int32 TotalShotsFired = 0;
	float TotalDamageApplied = 0.0f;
	float MinEnergyObserved = 100.0f;
	int32 RechargeStarts = 0;
	int32 RechargeRecoveries = 0;
	int32 OccludedEnemyPairs = 0;
	int32 ActiveEngagements = 0;
	int32 TotalRetreats = 0;
	int32 TotalRetreatFailures = 0;
	int32 TotalRetreatRecoveries = 0;
	FRTSCombatCoverSystem CoverSystem;
	TMap<FName, FName> GroupCoverSegment;
	TMap<FName, int32> CoverFeedbackBaseline;
	int32 CoverReservations = 0;
	int32 CoverReleases = 0;
	int32 CoverInvalidations = 0;
	int32 CoverMitigatedHits = 0;
	float CoverMitigatedDamage = 0.0f;
	FRTSFogOfWarState FogState;
	float FogRefreshAccumulator = 0.0f;
	FGarrisonState Garrison;
	FSupplyState Supply;
	FP9CoordState P9;
	TMap<FName, FP9SquadDispatchState> P9TacticsSquads;
	float P9TacticsDecisionAccumulator = 0.0f;
};
