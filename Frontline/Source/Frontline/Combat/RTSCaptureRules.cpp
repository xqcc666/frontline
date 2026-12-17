#include "RTSCaptureRules.h"

namespace RTSCaptureRules
{
	FRTSCaptureConfig MakeDefaultConfig()
	{
		return FRTSCaptureConfig();
	}

	void ResetState(FRTSCaptureState& State, const FRTSCaptureConfig& Config)
	{
		State = FRTSCaptureState();
		State.ProgressCells = 0;
		State.Owner = ERTSCaptureOwner::None;
		State.Winner = ERTSCaptureWinner::Ongoing;
		State.EndReason = ERTSCaptureEndReason::None;
		State.AccumulatorSeconds = 0.0;
		State.TicksProcessed = 0;
	}

	bool IsPointInZone(const FVector& Location, const FRTSCaptureConfig& Config)
	{
		const double Radius = static_cast<double>(FMath::Max(0.0f, Config.Radius));
		const double DX = static_cast<double>(Location.X) - static_cast<double>(Config.Center.X);
		const double DY = static_cast<double>(Location.Y) - static_cast<double>(Config.Center.Y);
		return (DX * DX + DY * DY) <= (Radius * Radius);
	}

	bool IsUnitEligible(const FVector& Location, bool bAlive, bool bRetreatingOrRecovering, const FRTSCaptureConfig& Config)
	{
		if (!bAlive || bRetreatingOrRecovering)
		{
			return false;
		}
		return IsPointInZone(Location, Config);
	}

	void ApplyCaptureTick(FRTSCaptureState& State, const FRTSCaptureConfig& Config, bool bFriendlyPresent, bool bEnemyPresent)
	{
		State.LastFriendlyScoreDeltaTenths = 0;
		State.LastEnemyScoreDeltaTenths = 0;
		State.LastProgressDeltaCells = 0;
		State.LastScoringSide = ERTSCaptureOwner::None;
		State.bFriendlyPresent = bFriendlyPresent;
		State.bEnemyPresent = bEnemyPresent;
		State.bContested = bFriendlyPresent && bEnemyPresent;
		if (State.bResolved)
		{
			return;
		}

		const int32 MaxCells = FMath::Max(1, Config.CaptureTicks);
		State.ProgressCells = FMath::Clamp(State.ProgressCells, -MaxCells, MaxCells);

		// Both present: contested, progress/owner frozen, no scoring.
		if (bFriendlyPresent && bEnemyPresent)
		{
			return;
		}

		// Nobody present: unowned partial progress decays toward 0; owned progress is kept as-is.
		if (!bFriendlyPresent && !bEnemyPresent)
		{
			if (State.Owner == ERTSCaptureOwner::None && State.ProgressCells != 0)
			{
				const int32 NewProgress = State.ProgressCells > 0 ? State.ProgressCells - 1 : State.ProgressCells + 1;
				State.LastProgressDeltaCells = NewProgress - State.ProgressCells;
				State.ProgressCells = NewProgress;
			}
			return;
		}

		if (bFriendlyPresent)
		{
			// Slot starts at fully blue-owned +60 and stays blue-only: score this slot, progress stays capped.
			if (State.ProgressCells >= MaxCells && State.Owner == ERTSCaptureOwner::Friendly)
			{
				const int32 Gain = FMath::Max(0, Config.ScoreTenthsPerTick);
				State.FriendlyScoreTenths += Gain;
				State.LastFriendlyScoreDeltaTenths = Gain;
				State.LastScoringSide = ERTSCaptureOwner::Friendly;
				return;
			}
			const int32 Start = State.ProgressCells;
			const int32 End = FMath::Min(MaxCells, Start + 1);
			State.ProgressCells = End;
			State.LastProgressDeltaCells = End - Start;
			if (End == 0 && State.Owner == ERTSCaptureOwner::Enemy)
			{
				State.Owner = ERTSCaptureOwner::None;
			}
			if (End >= MaxCells)
			{
				State.Owner = ERTSCaptureOwner::Friendly;
			}
			return;
		}

		// Red only.
		if (State.ProgressCells <= -MaxCells && State.Owner == ERTSCaptureOwner::Enemy)
		{
			const int32 Gain = FMath::Max(0, Config.ScoreTenthsPerTick);
			State.EnemyScoreTenths += Gain;
			State.LastEnemyScoreDeltaTenths = Gain;
			State.LastScoringSide = ERTSCaptureOwner::Enemy;
			return;
		}
		const int32 Start = State.ProgressCells;
		const int32 End = FMath::Max(-MaxCells, Start - 1);
		State.ProgressCells = End;
		State.LastProgressDeltaCells = End - Start;
		if (End == 0 && State.Owner == ERTSCaptureOwner::Friendly)
		{
			State.Owner = ERTSCaptureOwner::None;
		}
		if (End <= -MaxCells)
		{
			State.Owner = ERTSCaptureOwner::Enemy;
		}
	}

	FRTSCaptureAdvanceResult AdvanceState(FRTSCaptureState& State, const FRTSCaptureConfig& Config,
		double EffectiveMatchDeltaSeconds, bool bFriendlyPresent, bool bEnemyPresent, int32 FriendlyAlive, int32 EnemyAlive)
	{
		FRTSCaptureAdvanceResult Result;
		Result.Winner = State.Winner;
		Result.EndReason = State.EndReason;
		if (State.bResolved)
		{
			return Result;
		}

		State.bFriendlyPresent = bFriendlyPresent;
		State.bEnemyPresent = bEnemyPresent;
		State.bContested = bFriendlyPresent && bEnemyPresent;

		// 1. Elimination has priority over every capture/score/time result and is decided once per step.
		if (FriendlyAlive <= 0 || EnemyAlive <= 0)
		{
			State.bResolved = true;
			State.AccumulatorSeconds = 0.0;
			State.EndReason = ERTSCaptureEndReason::Elimination;
			if (FriendlyAlive <= 0 && EnemyAlive <= 0)
			{
				State.Winner = ERTSCaptureWinner::Draw;
			}
			else if (FriendlyAlive > 0)
			{
				State.Winner = ERTSCaptureWinner::Friendly;
			}
			else
			{
				State.Winner = ERTSCaptureWinner::Enemy;
			}
			Result.Winner = State.Winner;
			Result.EndReason = State.EndReason;
			return Result;
		}

		if (EffectiveMatchDeltaSeconds > 0.0)
		{
			State.AccumulatorSeconds += EffectiveMatchDeltaSeconds;
		}

		const double TickSeconds = FMath::Max(0.0001, Config.TickSeconds);
		const double Epsilon = 1e-9;
		const int32 MatchTicks = FMath::Max(1, Config.MatchTicks);
		const int32 GoalTenths = FMath::Max(1, Config.GoalScoreTenths);
		int32 Safety = 0;

		while (!State.bResolved && State.TicksProcessed < MatchTicks && State.AccumulatorSeconds + Epsilon >= TickSeconds && ++Safety <= 100000)
		{
			State.AccumulatorSeconds -= TickSeconds;
			if (State.AccumulatorSeconds < 0.0)
			{
				State.AccumulatorSeconds = 0.0;
			}
			++State.TicksProcessed;
			++Result.TicksProcessed;
			ApplyCaptureTick(State, Config, bFriendlyPresent, bEnemyPresent);

			// 2. Score limit has priority over time-up on the same slot.
			if (State.FriendlyScoreTenths >= GoalTenths)
			{
				State.bResolved = true;
				State.Winner = ERTSCaptureWinner::Friendly;
				State.EndReason = ERTSCaptureEndReason::ScoreLimit;
			}
			else if (State.EnemyScoreTenths >= GoalTenths)
			{
				State.bResolved = true;
				State.Winner = ERTSCaptureWinner::Enemy;
				State.EndReason = ERTSCaptureEndReason::ScoreLimit;
			}
			// 3. Time-up: higher score wins, equal scores draw.
			else if (State.TicksProcessed >= MatchTicks)
			{
				State.bResolved = true;
				State.EndReason = ERTSCaptureEndReason::TimeExpired;
				if (State.FriendlyScoreTenths > State.EnemyScoreTenths)
				{
					State.Winner = ERTSCaptureWinner::Friendly;
				}
				else if (State.EnemyScoreTenths > State.FriendlyScoreTenths)
				{
					State.Winner = ERTSCaptureWinner::Enemy;
				}
				else
				{
					State.Winner = ERTSCaptureWinner::Draw;
				}
			}
		}

		if (State.bResolved)
		{
			// Discard any remaining overshoot past the time boundary.
			State.AccumulatorSeconds = 0.0;
		}
		Result.Winner = State.Winner;
		Result.EndReason = State.EndReason;
		return Result;
	}

	double ConsumeEntryBufferTime(bool& bInOutBufferActive, double& InOutBufferRemaining, double DeltaSeconds)
	{
		const double Delta = FMath::Max(0.0, DeltaSeconds);
		if (!bInOutBufferActive)
		{
			return Delta;
		}
		if (Delta <= 0.0)
		{
			return 0.0;
		}
		const double PreviousRemaining = FMath::Max(0.0, InOutBufferRemaining);
		InOutBufferRemaining = FMath::Max(0.0, PreviousRemaining - Delta);
		if (PreviousRemaining > Delta)
		{
			return 0.0;
		}
		bInOutBufferActive = false;
		return FMath::Max(0.0, Delta - PreviousRemaining);
	}

	const TCHAR* OwnerLabel(ERTSCaptureOwner Owner)
	{
		switch (Owner)
		{
		case ERTSCaptureOwner::Friendly: return TEXT("Friendly");
		case ERTSCaptureOwner::Enemy: return TEXT("Enemy");
		default: return TEXT("None");
		}
	}

	const TCHAR* EndReasonLabel(ERTSCaptureEndReason Reason)
	{
		switch (Reason)
		{
		case ERTSCaptureEndReason::Elimination: return TEXT("Elimination");
		case ERTSCaptureEndReason::ScoreLimit: return TEXT("ScoreLimit");
		case ERTSCaptureEndReason::TimeExpired: return TEXT("TimeExpired");
		case ERTSCaptureEndReason::CampaignEvacuated: return TEXT("CampaignEvacuated");
		case ERTSCaptureEndReason::CampaignEliminated: return TEXT("CampaignEliminated");
		case ERTSCaptureEndReason::CampaignTimeout: return TEXT("CampaignTimeout");
		default: return TEXT("None");
		}
	}

	FString DescribeEndReason(const FRTSCaptureState& State, const FRTSCaptureConfig& Config)
	{
		if (!State.bResolved)
		{
			return TEXT("Ongoing");
		}
		const TCHAR* WinnerText = TEXT("Draw");
		if (State.Winner == ERTSCaptureWinner::Friendly) { WinnerText = TEXT("Friendly"); }
		else if (State.Winner == ERTSCaptureWinner::Enemy) { WinnerText = TEXT("Enemy"); }
		switch (State.EndReason)
		{
		case ERTSCaptureEndReason::Elimination:
			return FString::Printf(TEXT("Elimination: %s"), WinnerText);
		case ERTSCaptureEndReason::ScoreLimit:
			return FString::Printf(TEXT("ScoreLimit %.1f-%.1f: %s"), State.FriendlyScoreTenths / 10.0, State.EnemyScoreTenths / 10.0, WinnerText);
		case ERTSCaptureEndReason::TimeExpired:
			return FString::Printf(TEXT("TimeExpired %.1f-%.1f: %s"), State.FriendlyScoreTenths / 10.0, State.EnemyScoreTenths / 10.0, WinnerText);
		case ERTSCaptureEndReason::CampaignEvacuated:
		case ERTSCaptureEndReason::CampaignEliminated:
		case ERTSCaptureEndReason::CampaignTimeout:
			return FString::Printf(TEXT("%s: %s"), EndReasonLabel(State.EndReason), WinnerText);
		default:
			return FString::Printf(TEXT("Resolved: %s"), WinnerText);
		}
	}

	FString DescribeStatus(const FRTSCaptureState& State, const FRTSCaptureConfig& Config,
		bool bCaptureEnabled, bool bBufferActive, bool bFriendlyPresent, bool bEnemyPresent)
	{
		if (!bCaptureEnabled)
		{
			return TEXT("Disabled");
		}
		if (State.bResolved)
		{
			return DescribeEndReason(State, Config);
		}
		if (bBufferActive)
		{
			return TEXT("Buffer");
		}
		if (bFriendlyPresent && bEnemyPresent)
		{
			return TEXT("Contested");
		}
		if (State.Owner == ERTSCaptureOwner::Friendly)
		{
			return bFriendlyPresent ? TEXT("FriendlyHold") : TEXT("FriendlyUnmanned");
		}
		if (State.Owner == ERTSCaptureOwner::Enemy)
		{
			return bEnemyPresent ? TEXT("EnemyHold") : TEXT("EnemyUnmanned");
		}
		if (bFriendlyPresent) { return TEXT("FriendlyCapturing"); }
		if (bEnemyPresent) { return TEXT("EnemyCapturing"); }
		return TEXT("Neutral");
	}

	FRTSCampaignConfig MakeDefaultCampaignConfig()
	{
		FRTSCampaignConfig Config;
		Config.Relay = MakeDefaultConfig();
		Config.EvacCenter = FVector(-1068.0, -4000.0, 0.0);
		Config.EvacRadius = 700.0f;
		Config.TickSeconds = 0.1;
		Config.DefendHoldTicks = 150;
		Config.EvacHoldTicks = 20;
		Config.EvacRequiredUnits = 3;
		Config.MatchTicks = 1800;
		return Config;
	}

	void ResetCampaignState(FRTSCampaignState& State, const FRTSCampaignConfig& Config)
	{
		State = FRTSCampaignState();
		State.Phase = ERTSCampaignPhase::Briefing;
		State.bConfirmed = false;
		State.DefendHoldTicks = 0;
		State.EvacHoldTicks = 0;
		State.EvacRequiredUnits = 0;
		State.EvacPresentUnits = 0;
		State.bEvacReadyNow = false;
		State.MatchTicksProcessed = 0;
		State.AccumulatorSeconds = 0.0;
		State.bResolved = false;
		State.Winner = ERTSCaptureWinner::Ongoing;
		State.EndReason = ERTSCaptureEndReason::None;
		ResetState(State.Relay, Config.Relay);
	}

	bool ConfirmCampaignBriefing(FRTSCampaignState& State)
	{
		if (State.bResolved || State.bConfirmed || State.Phase != ERTSCampaignPhase::Briefing)
		{
			return false;
		}
		State.bConfirmed = true;
		State.Phase = ERTSCampaignPhase::Capture;
		return true;
	}

	bool IsPointInEvacZone(const FVector& Location, const FRTSCampaignConfig& Config)
	{
		const double Radius = static_cast<double>(FMath::Max(0.0f, Config.EvacRadius));
		const double DX = static_cast<double>(Location.X) - static_cast<double>(Config.EvacCenter.X);
		const double DY = static_cast<double>(Location.Y) - static_cast<double>(Config.EvacCenter.Y);
		return (DX * DX + DY * DY) <= (Radius * Radius);
	}

	bool IsUnitEvacEligible(const FVector& Location, bool bAlive, bool bRetreatingOrRecovering, const FRTSCampaignConfig& Config)
	{
		if (!bAlive || bRetreatingOrRecovering)
		{
			return false;
		}
		return IsPointInEvacZone(Location, Config);
	}

	namespace
	{
		void ResolveCampaignState(FRTSCampaignState& State, ERTSCaptureWinner Winner, ERTSCaptureEndReason Reason)
		{
			State.bResolved = true;
			State.Winner = Winner;
			State.EndReason = Reason;
			State.Phase = ERTSCampaignPhase::Resolved;
			State.AccumulatorSeconds = 0.0;
		}
	}

	void ApplyCampaignSlot(FRTSCampaignState& State, const FRTSCampaignConfig& Config,
		bool bFriendlyInRelay, bool bEnemyInRelay, int32 FriendlyAlive, int32 EvacEligibleCount)
	{
		if (State.bResolved)
		{
			return;
		}
		if (FriendlyAlive <= 0)
		{
			State.EvacRequiredUnits = 0;
			State.EvacPresentUnits = 0;
			State.bEvacReadyNow = false;
			ResolveCampaignState(State, ERTSCaptureWinner::Enemy, ERTSCaptureEndReason::CampaignEliminated);
			return;
		}
		const int32 MaxCells = FMath::Max(1, Config.Relay.CaptureTicks);
		switch (State.Phase)
		{
		case ERTSCampaignPhase::Capture:
		{
			ApplyCaptureTick(State.Relay, Config.Relay, bFriendlyInRelay, bEnemyInRelay);
			if (State.Relay.Owner == ERTSCaptureOwner::Friendly && State.Relay.ProgressCells >= MaxCells)
			{
				State.Phase = ERTSCampaignPhase::Defend;
				State.DefendHoldTicks = 0;
			}
			break;
		}
		case ERTSCampaignPhase::Defend:
		{
			ApplyCaptureTick(State.Relay, Config.Relay, bFriendlyInRelay, bEnemyInRelay);
			if (State.Relay.Owner == ERTSCaptureOwner::None || State.Relay.Owner == ERTSCaptureOwner::Enemy)
			{
				// A dropped to neutral (or flipped): fall back to takeover/capture and clear upload.
				State.Phase = ERTSCampaignPhase::Capture;
				State.DefendHoldTicks = 0;
			}
			else if (State.Relay.ProgressCells >= MaxCells && bFriendlyInRelay && !bEnemyInRelay)
			{
				++State.DefendHoldTicks;
				if (State.DefendHoldTicks >= FMath::Max(1, Config.DefendHoldTicks))
				{
					State.Phase = ERTSCampaignPhase::Evacuate;
					State.EvacHoldTicks = 0;
					State.EvacRequiredUnits = FMath::Min(FMath::Max(1, Config.EvacRequiredUnits), FriendlyAlive);
					State.EvacPresentUnits = FMath::Max(0, EvacEligibleCount);
					State.bEvacReadyNow = State.EvacPresentUnits >= State.EvacRequiredUnits;
				}
			}
			break;
		}
		case ERTSCampaignPhase::Evacuate:
		{
			State.EvacRequiredUnits = FMath::Min(FMath::Max(1, Config.EvacRequiredUnits), FriendlyAlive);
			State.EvacPresentUnits = FMath::Max(0, EvacEligibleCount);
			State.bEvacReadyNow = State.EvacPresentUnits >= State.EvacRequiredUnits;
			if (State.bEvacReadyNow)
			{
				++State.EvacHoldTicks;
				if (State.EvacHoldTicks >= FMath::Max(1, Config.EvacHoldTicks))
				{
					ResolveCampaignState(State, ERTSCaptureWinner::Friendly, ERTSCaptureEndReason::CampaignEvacuated);
				}
			}
			else
			{
				State.EvacHoldTicks = 0;
			}
			break;
		}
		default:
			break;
		}
	}

	FRTSCampaignAdvanceResult AdvanceCampaign(FRTSCampaignState& State, const FRTSCampaignConfig& Config,
		double EffectiveMatchDeltaSeconds, bool bFriendlyInRelay, bool bEnemyInRelay,
		int32 FriendlyAlive, int32 EvacEligibleCount)
	{
		FRTSCampaignAdvanceResult Result;
		Result.Phase = State.Phase;
		Result.Winner = State.Winner;
		Result.EndReason = State.EndReason;
		if (State.bResolved)
		{
			return Result;
		}
		if (State.Phase == ERTSCampaignPhase::Briefing || !State.bConfirmed)
		{
			return Result;
		}
		if (FriendlyAlive <= 0)
		{
			ResolveCampaignState(State, ERTSCaptureWinner::Enemy, ERTSCaptureEndReason::CampaignEliminated);
			State.EvacRequiredUnits = 0;
			State.EvacPresentUnits = 0;
			State.bEvacReadyNow = false;
			Result.Phase = State.Phase;
			Result.Winner = State.Winner;
			Result.EndReason = State.EndReason;
			return Result;
		}
		if (EffectiveMatchDeltaSeconds > 0.0)
		{
			State.AccumulatorSeconds += EffectiveMatchDeltaSeconds;
		}

		const double TickSeconds = FMath::Max(0.0001, Config.TickSeconds);
		const double Epsilon = 1e-9;
		const int32 MatchTicks = FMath::Max(1, Config.MatchTicks);
		int32 Safety = 0;
		while (!State.bResolved && State.MatchTicksProcessed < MatchTicks
			&& State.AccumulatorSeconds + Epsilon >= TickSeconds && ++Safety <= 100000)
		{
			State.AccumulatorSeconds -= TickSeconds;
			if (State.AccumulatorSeconds < 0.0)
			{
				State.AccumulatorSeconds = 0.0;
			}
			++State.MatchTicksProcessed;
			++Result.TicksProcessed;
			ApplyCampaignSlot(State, Config, bFriendlyInRelay, bEnemyInRelay, FriendlyAlive, EvacEligibleCount);
			// Last-slot priority: evacuation success already resolved wins over timeout.
			if (!State.bResolved && State.MatchTicksProcessed >= MatchTicks)
			{
				ResolveCampaignState(State, ERTSCaptureWinner::Enemy, ERTSCaptureEndReason::CampaignTimeout);
			}
		}
		if (State.bResolved)
		{
			State.AccumulatorSeconds = 0.0;
		}
		Result.Phase = State.Phase;
		Result.Winner = State.Winner;
		Result.EndReason = State.EndReason;
		return Result;
	}

	const TCHAR* CampaignPhaseLabel(ERTSCampaignPhase Phase)
	{
		switch (Phase)
		{
		case ERTSCampaignPhase::Briefing: return TEXT("Briefing");
		case ERTSCampaignPhase::Capture: return TEXT("Capture");
		case ERTSCampaignPhase::Defend: return TEXT("Defend");
		case ERTSCampaignPhase::Evacuate: return TEXT("Evacuate");
		case ERTSCampaignPhase::Resolved: return TEXT("Resolved");
		default: return TEXT("Unknown");
		}
	}

	FString DescribeCampaignEndReason(const FRTSCampaignState& State, const FRTSCampaignConfig& Config)
	{
		if (!State.bResolved)
		{
			return TEXT("Ongoing");
		}
		const TCHAR* WinnerText = TEXT("Draw");
		if (State.Winner == ERTSCaptureWinner::Friendly) { WinnerText = TEXT("Friendly"); }
		else if (State.Winner == ERTSCaptureWinner::Enemy) { WinnerText = TEXT("Enemy"); }
		const double TickSeconds = FMath::Max(0.0001, Config.TickSeconds);
		const double MatchSeconds = State.MatchTicksProcessed * TickSeconds;
		switch (State.EndReason)
		{
		case ERTSCaptureEndReason::CampaignEvacuated:
			return FString::Printf(TEXT("CampaignEvacuated match=%.1fs: %s"), MatchSeconds, WinnerText);
		case ERTSCaptureEndReason::CampaignEliminated:
			return FString::Printf(TEXT("CampaignEliminated match=%.1fs: %s"), MatchSeconds, WinnerText);
		case ERTSCaptureEndReason::CampaignTimeout:
			return FString::Printf(TEXT("CampaignTimeout match=%.1fs: %s"), MatchSeconds, WinnerText);
		default:
			return FString::Printf(TEXT("Resolved match=%.1fs: %s"), MatchSeconds, WinnerText);
		}
	}

	FString DescribeCampaignStatus(const FRTSCampaignState& State, const FRTSCampaignConfig& Config,
		bool bBriefingActive, bool bFriendlyInRelay, bool bEnemyInRelay, int32 EvacEligibleCount, int32 FriendlyAlive)
	{
		if (State.bResolved)
		{
			return DescribeCampaignEndReason(State, Config);
		}
		if (bBriefingActive || State.Phase == ERTSCampaignPhase::Briefing)
		{
			return TEXT("CampaignBriefing: awaiting confirmation (frozen)");
		}
		const double TickSeconds = FMath::Max(0.0001, Config.TickSeconds);
		const int32 MaxCells = FMath::Max(1, Config.Relay.CaptureTicks);
		const bool bContested = bFriendlyInRelay && bEnemyInRelay;
		switch (State.Phase)
		{
		case ERTSCampaignPhase::Capture:
			return FString::Printf(TEXT("CampaignCapture p=%d owner=%s in=%d/%d contested=%d"),
				State.Relay.ProgressCells, OwnerLabel(State.Relay.Owner),
				bFriendlyInRelay ? 1 : 0, bEnemyInRelay ? 1 : 0, bContested ? 1 : 0);
		case ERTSCampaignPhase::Defend:
		{
			const bool bSoloHold = State.Relay.Owner == ERTSCaptureOwner::Friendly
				&& State.Relay.ProgressCells >= MaxCells && bFriendlyInRelay && !bEnemyInRelay;
			return FString::Printf(TEXT("CampaignDefend p=%d owner=%s hold=%.1f/%.1fs solo=%d contested=%d in=%d/%d"),
				State.Relay.ProgressCells, OwnerLabel(State.Relay.Owner),
				State.DefendHoldTicks * TickSeconds, FMath::Max(1, Config.DefendHoldTicks) * TickSeconds,
				bSoloHold ? 1 : 0, bContested ? 1 : 0, bFriendlyInRelay ? 1 : 0, bEnemyInRelay ? 1 : 0);
		}
		case ERTSCampaignPhase::Evacuate:
		{
			const int32 Required = FriendlyAlive > 0 ? FMath::Min(FMath::Max(1, Config.EvacRequiredUnits), FriendlyAlive) : 0;
			const bool bReady = Required > 0 && EvacEligibleCount >= Required;
			return FString::Printf(TEXT("CampaignEvacuate hold=%.1f/%.1fs units=%d/%d ready=%d"),
				State.EvacHoldTicks * TickSeconds, FMath::Max(1, Config.EvacHoldTicks) * TickSeconds,
				FMath::Max(0, EvacEligibleCount), Required, bReady ? 1 : 0);
		}
		default:
			return TEXT("CampaignResolved");
		}
	}
}
