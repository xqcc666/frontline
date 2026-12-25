#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "../Movement/RTSFormationPlanner.h"
#include "RTSSquadMovementSubsystem.generated.h"

class AActor;

enum class ERTSSquadOrderType : uint8 { Move, Stop, Test, Attack, AttackMove, Retreat, Capture, EnterBuilding, TakeCover, Repair, Follow, HoldPosition };
enum class ERTSSquadOrderSource : uint8 { Player, AI, Mission };
enum class ERTSSquadOrderResult : uint8
{
	Accepted, Queued, Arrived, Stopped, TestReceived, Replaced, Cancelled, UnknownGroup, NoMembers, Paused,
	Unsupported, InvalidTarget, InvalidParameters, StaleSequence, Protected, QueueFull, NoSpace, NoPath, Stalled, TimedOut,
	TargetLost, Terminal
};

struct FRTSSquadOrder
{
	ERTSSquadOrderType Type = ERTSSquadOrderType::Move;
	ERTSSquadOrderSource Source = ERTSSquadOrderSource::Player;
	FVector Destination = FVector::ZeroVector;
	// Attack only: enemy combat unit key validated against URTSCombatSimulation. Other orders clear it.
	FName TargetUnitKey = NAME_None;
	ERTSFormation Formation = ERTSFormation::Compact;
	float Speed = 520.0f;
	float TimeoutSeconds = 18.0f;
	int32 Priority = 0;
	// Zero assigns the next world sequence; a supplied value must exceed this group's last accepted sequence.
	uint64 Sequence = 0;
	bool bInterruptible = true;
	bool bQueue = false;
};

struct FRTSSquadFeedback
{
	FName Group;
	uint64 Sequence = 0;
	ERTSSquadOrderSource Source = ERTSSquadOrderSource::Player;
	ERTSSquadOrderResult Result = ERTSSquadOrderResult::UnknownGroup;
	FVector Destination = FVector::ZeroVector;
	FName Member; // Set for per-member failures.
};

struct FRTSSquadMemberState
{
	FName Key;
	TWeakObjectPtr<AActor> Actor;
	TOptional<FVector> Slot;
	bool bArrived = false;
};

// Ordered read-only queue snapshot for HUD/controllers.
struct FRTSSquadQueueSnapshot
{
	FName Group;
	bool bValid = false;
	bool bHasActive = false;
	// True while AttackMove/Attack is halted by an engagement; timeout and path stall are frozen.
	bool bTemporaryPause = false;
	bool bHolding = false;
	float ActiveElapsedSeconds = 0.0f;
	FRTSSquadOrder Active;
	// FIFO pending orders; Pending[0] is next.
	TArray<FRTSSquadOrder> Pending;
	// Active first (when present), then Pending in execution order.
	TArray<FRTSSquadOrder> Ordered;
};

// Plain C++ (non-reflected) ORCA bridge types; no UObject layout change.
enum class ERTSSquadOrcaStatus : uint8 { FeasibleUnchanged, FeasibleChanged, Infeasible };

struct FRTSSquadOrcaNeighbor
{
	FVector Position = FVector::ZeroVector;
	FVector Velocity = FVector::ZeroVector;
	double Responsibility = 0.5;
};

struct FRTSSquadOrcaRequest
{
	FVector Position = FVector::ZeroVector;
	FVector PreferredVelocity = FVector::ZeroVector;
	double DeltaSeconds = 0.05;
	double Radius = FRTSFormationPlanner::Radius;
	double TimeHorizon = 1.0;
	TArray<FRTSSquadOrcaNeighbor> Neighbors;
};

struct FRTSSquadOrcaResult
{
	bool bExecuted = false;
	ERTSSquadOrcaStatus Status = ERTSSquadOrcaStatus::FeasibleUnchanged;
	FVector Velocity = FVector::ZeroVector;
};

UCLASS()
class FRONTLINE_API URTSSquadMovementSubsystem : public UTickableWorldSubsystem
{
	GENERATED_BODY()

public:
	static constexpr int32 QueueCapacity = 8;
	// The baseline members are discovered lazily. Future actors may register/unregister explicitly.
	bool RegisterMember(AActor& Actor);
	void UnregisterMember(AActor& Actor);
	void RefreshMembers();
	FRTSSquadFeedback SubmitOrder(FName Group, const FRTSSquadOrder& Order);
	TArray<FRTSSquadFeedback> SubmitOrders(TConstArrayView<FName> Groups, const FRTSSquadOrder& Order);
	FRTSSquadFeedback CancelOrder(FName Group, uint64 Sequence);
	// Terminal settlement: stop every group's active order (including protected retreat), clear pending/standby and reject new orders.
	void LockForTerminal();
	bool IsTerminalLocked() const;
	bool IsRetreating(FName Group) const;
	bool IsRetreating() const;
	/** True if a group entry exists in movement state, even when it has no members. */
	bool HasGroup(FName Group) const;
	/** Removes a group only when it has no members, active/pending orders, center, sequence or other prior state. */
	bool RemoveEmptyGroupIfPristine(FName Group);
	void SetSquadSpeedScale(FName Group, float Scale);
	void SetSquadSpeedScale(float Scale);
	TArray<FRTSSquadMemberState> GetMembers(FName Group) const;
	FRTSSquadQueueSnapshot GetQueueSnapshot(FName Group) const;
	bool TryGetQueueSnapshot(FName Group, FRTSSquadQueueSnapshot& OutSnapshot) const;
	bool GetActiveOrder(FName Group, FRTSSquadOrder& OutOrder) const;
	TArray<FRTSSquadFeedback> GetRecentFeedback() const { return Feedback; }
	// Thin static bridge to the existing RTSNavLab::SolveOrca body. Not reflected; mutates existing NavLab stats for World.
	static FRTSSquadOrcaResult SolveOrcaStep(UWorld* World, const FRTSSquadOrcaRequest& Request);
	virtual void Tick(float DeltaTime) override;
	virtual TStatId GetStatId() const override { RETURN_QUICK_DECLARE_CYCLE_STAT(URTSSquadMovementSubsystem, STATGROUP_Tickables); }
	virtual void OnWorldEndPlay(UWorld& InWorld) override;
	virtual void Deinitialize() override;

protected:
	virtual bool DoesSupportWorldType(EWorldType::Type WorldType) const override;

private:
	struct FMember
	{
		TWeakObjectPtr<AActor> Actor;
		TOptional<FVector> Slot;
		TArray<FVector> Path;
		int32 Waypoint = 0;
		float BlockedSeconds = 0;
		float SideSeconds = 0;
		double BestDistance = TNumericLimits<double>::Max();
		int32 Side = 0;
		int32 PriorityRank = 0;
		FVector Heading = FVector::ZeroVector;
		bool bRetried = false;
		bool bArrived = false;
		bool bCoordinatedWait = false;
		// Proactive standby yield state (cleared by ClearMotion on new orders/stop).
		bool bStandbyInit = false;
		bool bHasCorridorPrev = false;
		FVector StandbyHome = FVector::ZeroVector;
		FVector StandbyDir = FVector::ZeroVector;
		FVector CorridorPrev = FVector::ZeroVector;
		FVector CorridorVel = FVector::ZeroVector;
		int32 StandbySide = 0;
		int32 StandbyPhase = 0;
		float StandbyHold = 0.0f;
		float StandbyCooldown = 0.0f;
		float StandbyStuck = 0.0f;
		// Last adopted non-zero infantry move heading; later stationary substeps finish facing at limited turn rate.
		bool bPendingFace = false;
		float PendingFaceYaw = 0.0f;
		// Vehicle finite turn-time credit per no-translation phase; reset only by real displacement or a new order/ClearMotion.
		float VehTurnCreditUsedDeg = 0.0f;
		FVector VehTurnCreditAnchor = FVector::ZeroVector;
		bool bVehTurnCreditAnchorSet = false;
		// Turn-rate telemetry (RTS.Turn.*): current continuous turn; reset by ClearMotion.
		bool bTurnActive = false;
		float TurnStartYaw = 0.0f;
		float TurnTargetYaw = 0.0f;
		float TurnLastYaw = 0.0f;
		float TurnRateDeg = 0.0f;
		float TurnDuration = 0.0f;
		float TurnMaxStepDeg = 0.0f;
		float TurnOverBudgetDeg = 0.0f;
		float TurnMaxDrift = 0.0f;
		FVector TurnStartPos = FVector::ZeroVector;
		FVector TurnLastPos = FVector::ZeroVector;
		FName TurnGroupKey;
		FName TurnMemberKey;
	};
	struct FGroup
	{
		TMap<FName, FMember> Members;
		TArray<FRTSSquadOrder> Pending;
		TOptional<FRTSSquadOrder> Active;
		TOptional<FVector> Center;
		uint64 LastSequence = 0;
		float Elapsed = 0;
		float SpeedScale = 1.0f;
		bool bTemporaryPause = false;
		bool bTargetInvalid = false;
	};

	UFUNCTION()
	void MemberEnded(AActor* Actor, EEndPlayReason::Type Reason);
	FRTSSquadFeedback Publish(FName Group, const FRTSSquadOrder& Order, ERTSSquadOrderResult Result, FName Member = NAME_None);
	bool BeginOrder(FName Key, FGroup& Group, const FRTSSquadOrder& Order);
	bool ResolveAttackDestination(FName Key, FName TargetUnitKey, FVector& OutDestination) const;
	void ClearMotion(FGroup& Group);
	void FinishOrder(FName Key, FGroup& Group, ERTSSquadOrderResult Result, FName Member = NAME_None);
	bool ReserveSlots(FName Key, FGroup& Group, const TArray<FName>& MemberKeys);
	void AdvanceGroup(FName Key, FGroup& Group, float DeltaTime, int32& PathBudget);
	void AdvanceStandby(FName Key, FGroup& Group, float DeltaTime);
	bool AdvanceMember(FMember& Member, const FGroup& SelfGroup, float Speed, float DeltaTime);
	bool IsHigherPriority(const FGroup& SelfGroup, const FMember& Self, const FGroup& OtherGroup, const FMember& Other) const;
	void ResetState();

	TMap<FName, FGroup> Squads;
	TMap<TWeakObjectPtr<AActor>, TPair<FName, FName>> Membership;
	TArray<FRTSSquadFeedback> Feedback;
	uint64 LastSequence = 0;
	bool bDiscovered = false;
	bool bEnding = false;
};
