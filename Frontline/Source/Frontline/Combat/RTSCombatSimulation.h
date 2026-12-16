#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "../Selection/RTSSelectionMember.h"
#include "RTSCoverSystem.h"
#include "RTSCombatSimulation.generated.h"

class ARTSSelectionMember;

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

	bool IsScenarioStarted() const { return bScenarioStarted; }
	ERTSCombatOutcome GetOutcome() const { return Outcome; }
	FRTSCombatSnapshot GetSnapshot() const;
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

	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override { RETURN_QUICK_DECLARE_CYCLE_STAT(URTSCombatSimulation, STATGROUP_Tickables); }
	virtual void Deinitialize() override;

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
	FSquadState* FindSquad(FName GroupKey);
	const FSquadState* FindSquad(FName GroupKey) const;
	FSquadState& EnsureSquad(FName GroupKey, ERTSCombatFaction Faction);
	int32 FindUnitIndexByKey(FName UnitKey) const;
	int32 CountAliveInSquad(FName GroupKey) const;
	void HandleSquadCasualty(FName GroupKey);
	void UpdateSquadStates(float Dt);
	void UpdateEnemyAI(float Dt, bool bAllowAcquire);
	void EmitEnemyAIEvent(FName GroupKey, FName TargetKey, float Value, const FString& Text);
	void StopEnemyAIMovement(const TCHAR* Reason);
	bool ComputeEnemyRallyPoint(const FSquadState& Squad, FVector& OutRally) const;
	bool FindEnemyMoveDestination(const FVector& Desired, const FVector& Centroid, int32 AliveCount,
		const TArray<FVector>& AvoidLocations, float AvoidRadius, FVector& OutDestination) const;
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

	TArray<FUnit> Units;
	TMap<FName, FSquadState> Squads;
	TMap<FName, FEnemyAIState> EnemyAIStates;
	FRTSCombatTuning Tuning;
	TArray<FRTSCombatEvent> RecentEvents;
	ERTSCombatOutcome Outcome = ERTSCombatOutcome::Ongoing;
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
};
