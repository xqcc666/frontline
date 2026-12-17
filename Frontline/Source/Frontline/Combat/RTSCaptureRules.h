#pragma once

#include "CoreMinimal.h"

/** Plain (non-reflected) rule tuning for the A relay capture mode. */
struct FRTSCaptureConfig
{
	FVector Center = FVector(-1068.0, -1230.0, 0.0);
	float Radius = 520.0f;
	double TickSeconds = 0.1;
	int32 CaptureTicks = 60;          // p range -60..+60 (6s)
	int32 ScoreTenthsPerTick = 1;     // +0.1 point per held 0.1s tick
	int32 GoalScoreTenths = 300;      // 30.0 points
	int32 MatchTicks = 1200;          // 120s match clock after entry buffer
};

enum class ERTSCaptureOwner : uint8
{
	None,
	Friendly,
	Enemy
};

enum class ERTSCaptureWinner : uint8
{
	Ongoing,
	Friendly,
	Enemy,
	Draw
};

enum class ERTSCaptureEndReason : uint8
{
	None,
	Elimination,
	ScoreLimit,
	TimeExpired,
	CampaignEvacuated,
	CampaignEliminated,
	CampaignTimeout
};

/** Plain mutable rule state; the simulation owns the only live instance. */
struct FRTSCaptureState
{
	int32 ProgressCells = 0;             // signed p, blue positive / red negative, -60..+60
	ERTSCaptureOwner Owner = ERTSCaptureOwner::None;
	int32 FriendlyScoreTenths = 0;
	int32 EnemyScoreTenths = 0;
	double AccumulatorSeconds = 0.0;     // remainder toward next fixed 0.1s settlement slot
	int32 TicksProcessed = 0;            // settlement ticks consumed since buffer end
	bool bFriendlyPresent = false;
	bool bEnemyPresent = false;
	bool bContested = false;
	ERTSCaptureOwner LastScoringSide = ERTSCaptureOwner::None;
	int32 LastFriendlyScoreDeltaTenths = 0;
	int32 LastEnemyScoreDeltaTenths = 0;
	int32 LastProgressDeltaCells = 0;
	bool bResolved = false;
	ERTSCaptureWinner Winner = ERTSCaptureWinner::Ongoing;
	ERTSCaptureEndReason EndReason = ERTSCaptureEndReason::None;
};

struct FRTSCaptureAdvanceResult
{
	int32 TicksProcessed = 0;
	ERTSCaptureWinner Winner = ERTSCaptureWinner::Ongoing;
	ERTSCaptureEndReason EndReason = ERTSCaptureEndReason::None;
};

/** Campaign phase for the single-player first mission (RTS.Capture=2). */
enum class ERTSCampaignPhase : uint8
{
	Briefing,
	Capture,
	Defend,
	Evacuate,
	Resolved
};

/** Plain campaign tuning: A relay reuse + south E evacuation. */
struct FRTSCampaignConfig
{
	FRTSCaptureConfig Relay;
	FVector EvacCenter = FVector(-1068.0, -4000.0, 0.0);
	float EvacRadius = 700.0f;
	double TickSeconds = 0.1;
	int32 DefendHoldTicks = 150;      // 15s blue full-control solo-defend upload
	int32 EvacHoldTicks = 20;         // 2s continuous evacuation presence
	int32 EvacRequiredUnits = 3;      // or all surviving friendly units when fewer than 3
	int32 MatchTicks = 1800;          // 180s match clock after entry buffer
};

/** Plain per-round campaign state; each round owns an independent instance. */
struct FRTSCampaignState
{
	ERTSCampaignPhase Phase = ERTSCampaignPhase::Briefing;
	bool bConfirmed = false;
	FRTSCaptureState Relay;
	int32 DefendHoldTicks = 0;
	int32 EvacHoldTicks = 0;
	int32 EvacRequiredUnits = 0;
	int32 EvacPresentUnits = 0;
	bool bEvacReadyNow = false;
	int32 MatchTicksProcessed = 0;
	double AccumulatorSeconds = 0.0;
	bool bResolved = false;
	ERTSCaptureWinner Winner = ERTSCaptureWinner::Ongoing;
	ERTSCaptureEndReason EndReason = ERTSCaptureEndReason::None;
};

struct FRTSCampaignAdvanceResult
{
	int32 TicksProcessed = 0;
	ERTSCampaignPhase Phase = ERTSCampaignPhase::Briefing;
	ERTSCaptureWinner Winner = ERTSCaptureWinner::Ongoing;
	ERTSCaptureEndReason EndReason = ERTSCaptureEndReason::None;
};

namespace RTSCaptureRules
{
	FRTSCaptureConfig MakeDefaultConfig();
	void ResetState(FRTSCaptureState& State, const FRTSCaptureConfig& Config);

	/** Inclusive XY radius check; Z is ignored (ground projection). */
	bool IsPointInZone(const FVector& Location, const FRTSCaptureConfig& Config);

	/** Alive, not retreating/recovering, actual actor position inside the inclusive circle. */
	bool IsUnitEligible(const FVector& Location, bool bAlive, bool bRetreatingOrRecovering, const FRTSCaptureConfig& Config);

	/** Pure per-0.1s slot update of p, ownership and scoring. */
	void ApplyCaptureTick(FRTSCaptureState& State, const FRTSCaptureConfig& Config, bool bFriendlyPresent, bool bEnemyPresent);

	/**
	 * One arbitration step: elimination first, then consume effective post-buffer match time on fixed 0.1s slots,
	 * then score limit, then time limit (last scoring slot wins before time-up on the same slot).
	 * Once resolved it never writes again.
	 */
	FRTSCaptureAdvanceResult AdvanceState(FRTSCaptureState& State, const FRTSCaptureConfig& Config,
		double EffectiveMatchDeltaSeconds, bool bFriendlyPresent, bool bEnemyPresent, int32 FriendlyAlive, int32 EnemyAlive);

	/** Splits a tick across the entry buffer boundary; returns only the post-buffer effective part. */
	double ConsumeEntryBufferTime(bool& bInOutBufferActive, double& InOutBufferRemaining, double DeltaSeconds);

	FString DescribeStatus(const FRTSCaptureState& State, const FRTSCaptureConfig& Config,
		bool bCaptureEnabled, bool bBufferActive, bool bFriendlyPresent, bool bEnemyPresent);
	FString DescribeEndReason(const FRTSCaptureState& State, const FRTSCaptureConfig& Config);
	const TCHAR* OwnerLabel(ERTSCaptureOwner Owner);
	const TCHAR* EndReasonLabel(ERTSCaptureEndReason Reason);

	FRTSCampaignConfig MakeDefaultCampaignConfig();
	void ResetCampaignState(FRTSCampaignState& State, const FRTSCampaignConfig& Config);
	/** Briefing -> Capture. Returns false if already confirmed or resolved. */
	bool ConfirmCampaignBriefing(FRTSCampaignState& State);
	bool IsPointInEvacZone(const FVector& Location, const FRTSCampaignConfig& Config);
	bool IsUnitEvacEligible(const FVector& Location, bool bAlive, bool bRetreatingOrRecovering, const FRTSCampaignConfig& Config);
	/** One 0.1s campaign slot update (phase, A capture/defend, evacuation hold). */
	void ApplyCampaignSlot(FRTSCampaignState& State, const FRTSCampaignConfig& Config,
		bool bFriendlyInRelay, bool bEnemyInRelay, int32 FriendlyAlive, int32 EvacEligibleCount);
	/**
	 * Pure campaign arbitration: frozen in briefing, blue wipeout first, then fixed post-buffer slots;
	 * per slot: evacuation success > timeout; ignores relay score limit and enemy elimination.
	 */
	FRTSCampaignAdvanceResult AdvanceCampaign(FRTSCampaignState& State, const FRTSCampaignConfig& Config,
		double EffectiveMatchDeltaSeconds, bool bFriendlyInRelay, bool bEnemyInRelay,
		int32 FriendlyAlive, int32 EvacEligibleCount);
	FString DescribeCampaignStatus(const FRTSCampaignState& State, const FRTSCampaignConfig& Config,
		bool bBriefingActive, bool bFriendlyInRelay, bool bEnemyInRelay, int32 EvacEligibleCount, int32 FriendlyAlive);
	FString DescribeCampaignEndReason(const FRTSCampaignState& State, const FRTSCampaignConfig& Config);
	const TCHAR* CampaignPhaseLabel(ERTSCampaignPhase Phase);
}
