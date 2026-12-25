#include "RTSCombatSimulation.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "../Movement/RTSFormationPlanner.h"
#include "../Squads/RTSSquadMovementSubsystem.h"
#include "../Core/RTSGameMode.h"
#include "../Vehicles/RTSVehicleLab.h"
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

static TAutoConsoleVariable<int32> CVarRTSP9Coord(
	TEXT("RTS.P9Coord"),
	1,
	TEXT("P9 G2 infantry request -> G7 armored support coordination (Test_Combat only): 1 = enabled (default), 0 = disabled (original behavior)."),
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

	// P9 pure coordination helpers (kept free of live state).
	namespace RTSP9
	{
		constexpr float MinSwitchIntervalSeconds = 1.5f;

		enum class EEligibility : uint8
		{
			Ok,
			Disabled,
			NoShooter,
			ShooterRetreating,
			NoTarget,
			TargetDead,
			SameFaction,
			OutOfRange,
			NoLineOfSight,
			NotVisible
		};

		const TCHAR* EligibilityName(EEligibility E)
		{
			switch (E)
			{
			case EEligibility::Ok: return TEXT("ok");
			case EEligibility::Disabled: return TEXT("coord_disabled");
			case EEligibility::NoShooter: return TEXT("vehicle_lost");
			case EEligibility::ShooterRetreating: return TEXT("vehicle_retreat");
			case EEligibility::NoTarget: return TEXT("target_lost");
			case EEligibility::TargetDead: return TEXT("target_dead");
			case EEligibility::SameFaction: return TEXT("invalid_target");
			case EEligibility::OutOfRange: return TEXT("out_of_range");
			case EEligibility::NoLineOfSight: return TEXT("no_los");
			case EEligibility::NotVisible: return TEXT("target_not_visible");
			default: return TEXT("invalid_target");
			}
		}

		FName ReasonFromEligibility(EEligibility E)
		{
			return FName(EligibilityName(E));
		}

		struct FSupportCheckInput
		{
			bool bEnabled = false;
			bool bShooterAlive = false;
			bool bShooterWithdrawing = false;
			bool bTargetIndexValid = false;
			bool bTargetAlive = false;
			bool bOpposingFaction = false;
			float Distance = 0.0f;
			float Range = 0.0f;
			bool bLineOfSight = false;
			bool bFogVisible = false;
			bool bG2LocalSight = false;
		};

		EEligibility EvaluateSupport(const FSupportCheckInput& In)
		{
			if (!In.bEnabled) { return EEligibility::Disabled; }
			if (!In.bShooterAlive) { return EEligibility::NoShooter; }
			if (In.bShooterWithdrawing) { return EEligibility::ShooterRetreating; }
			if (!In.bTargetIndexValid) { return EEligibility::NoTarget; }
			if (!In.bTargetAlive) { return EEligibility::TargetDead; }
			if (!In.bOpposingFaction) { return EEligibility::SameFaction; }
			if (!In.bFogVisible) { return EEligibility::NotVisible; }
			if (!In.bG2LocalSight) { return EEligibility::NotVisible; }
			if (!FMath::IsFinite(In.Distance) || In.Distance > In.Range) { return EEligibility::OutOfRange; }
			if (!In.bLineOfSight) { return EEligibility::NoLineOfSight; }
			return EEligibility::Ok;
		}

		/** Pure guard: only a shot whose target was actually selected by legal P9 counts as support fire. */
		bool IsP9SelectedSupportShot(bool bAttackerVehicle, bool bEnemyG7, bool bP9TargetSelected, bool bAccepted,
			FName AcceptedKey, FName TargetKey)
		{
			return bAttackerVehicle && bEnemyG7 && bP9TargetSelected && bAccepted
				&& !AcceptedKey.IsNone() && AcceptedKey == TargetKey;
		}

		enum class EAcceptDecision : uint8
		{
			NoRequest,
			Disabled,
			Dedupe,
			DebounceReject,
			Accept
		};

		const TCHAR* AcceptDecisionName(EAcceptDecision D)
		{
			switch (D)
			{
			case EAcceptDecision::NoRequest: return TEXT("no_request");
			case EAcceptDecision::Disabled: return TEXT("disabled");
			case EAcceptDecision::Dedupe: return TEXT("dedupe");
			case EAcceptDecision::DebounceReject: return TEXT("debounce_reject");
			case EAcceptDecision::Accept: return TEXT("accept");
			default: return TEXT("none");
			}
		}

		EAcceptDecision DecideAccept(bool bEnabled, FName RequestedKey, FName AcceptedKey, bool bAcceptedActive,
			float NowSeconds, float AcceptedSinceSeconds, float MinSwitchSeconds)
		{
			if (!bEnabled) { return EAcceptDecision::Disabled; }
			if (RequestedKey.IsNone()) { return EAcceptDecision::NoRequest; }
			if (bAcceptedActive && AcceptedKey == RequestedKey) { return EAcceptDecision::Dedupe; }
			if (bAcceptedActive && AcceptedKey != RequestedKey && (NowSeconds - AcceptedSinceSeconds) < FMath::Max(0.0f, MinSwitchSeconds))
			{
				return EAcceptDecision::DebounceReject;
			}
			return EAcceptDecision::Accept;
		}

	}

	// Internal enemy squad AI (Test_Combat only, G2 red squad). All state lives on the combat subsystem.
	const FName EnemyAIGroupId(TEXT("P02_Combat_G2"));
	// P8 reinforcement establishment groups (counted separately from the original G1/G3/G4 roster).
	const FName CombatGroupG5Id(TEXT("P02_Combat_G5"));
	const FName CombatGroupG6Id(TEXT("P02_Combat_G6"));
	const FName CombatGroupG7Id(TEXT("P02_Combat_G7"));
	constexpr float P8AimToleranceDeg = 1.0f;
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

	// P9 autonomous tactics decision core. Pure, deterministic, shared by live dispatch and RTS.P9TacticsProbe.
	// Group keys are identity/stable tie-break only; roles, scores, initiative and flank direction derive from situation.
	namespace RTSP9Tactics
	{
		enum class ERole : uint8 { Standby = 0, Hold = 1, Support = 2, Flank = 3 };

		constexpr float ArrivalRadiusCm = 350.0f;
		constexpr float RetryBackoffSeconds = 3.0f;
		constexpr float ProgressLogIntervalSeconds = 2.5f;
		constexpr float ProgressLogDistanceCm = 600.0f;
		constexpr float ExclusionRadiusCm = 900.0f;
		constexpr float SwitchDwellSeconds = 1.5f;
		constexpr float SwitchScoreMargin = 6.0f;
		constexpr float DestinationToleranceCm = 600.0f;
		constexpr float MemorySecondsDefault = 6.0f;
		constexpr float FailureCooldownSeconds = 12.0f;
		constexpr float FailureExclusionRadiusCm = 700.0f;
		constexpr int32 MaxFailureRecords = 6;
		constexpr int32 MaxConsecutiveFailures = 3;
		constexpr float StandbyAfterFailuresSeconds = 6.0f;
		constexpr float SideSwitchScoreMargin = 8.0f;
		constexpr int32 PathCheckBudgetPerDecisionTick = 12;
		constexpr int32 PathCheckBudgetPerSquad = 8;
		constexpr int32 MaxMembersPathChecked = 4;

		const TCHAR* RoleName(ERole Role)
		{
			switch (Role)
			{
			case ERole::Hold: return TEXT("hold");
			case ERole::Support: return TEXT("support");
			case ERole::Flank: return TEXT("flank");
			default: return TEXT("standby");
			}
		}

		struct FKnownContact
		{
			FName UnitKey = NAME_None;
			FVector Location = FVector::ZeroVector;
			float Age = 0.0f;
			bool bVisible = false;
		};

		struct FSquadSituation
		{
			FName GroupKey = NAME_None;
			FVector Centroid = FVector::ZeroVector;
			int32 Alive = 0;
			int32 InitialAlive = 0;
			float Suppression = 0.0f;
			float Morale = 100.0f;
		};

		struct FClaim
		{
			FName GroupKey = NAME_None;
			ERole Role = ERole::Standby;
			FVector Destination = FVector::ZeroVector;
			FVector Centroid = FVector::ZeroVector;
		};

		struct FContext
		{
			FVector ObjectiveCenter = FVector::ZeroVector;
			float ObjectiveRadius = 0.0f;
			bool bHasObjective = false;
			float MemorySeconds = MemorySecondsDefault;
			TArray<FKnownContact> Contacts;
		};

		struct FCandidate
		{
			ERole Role = ERole::Standby;
			float Score = 0.0f;
			FVector Desired = FVector::ZeroVector;
			int32 Side = 0;
			FName Reason = NAME_None;
		};

		struct FDecision
		{
			FName GroupKey = NAME_None;
			ERole Role = ERole::Standby;
			float Score = 0.0f;
			FVector Desired = FVector::ZeroVector;
			int32 Side = 0;
			FName Reason = NAME_None;
		};

		bool IsFreshContact(const FKnownContact& Contact, float MemorySeconds)
		{
			return FMath::IsFinite(Contact.Age) && Contact.Age <= FMath::Max(0.0f, MemorySeconds)
				&& !Contact.Location.ContainsNaN();
		}

		void BuildKnownContacts(const TArray<FRTSFogVisibleUnit>& Visible, const TArray<FRTSFogMemoryEntry>& Memory,
			float MemorySeconds, TArray<FKnownContact>& OutContacts)
		{
			OutContacts.Reset();
			TSet<FName> SeenKeys;
			for (const FRTSFogVisibleUnit& Unit : Visible)
			{
				if (Unit.Location.ContainsNaN())
				{
					continue;
				}
				FKnownContact Contact;
				Contact.UnitKey = Unit.UnitKey;
				Contact.Location = Unit.Location;
				Contact.Age = 0.0f;
				Contact.bVisible = true;
				OutContacts.Add(Contact);
				if (!Unit.UnitKey.IsNone())
				{
					SeenKeys.Add(Unit.UnitKey);
				}
			}
			const float MaxAge = FMath::Max(0.0f, MemorySeconds);
			for (const FRTSFogMemoryEntry& Entry : Memory)
			{
				if (!Entry.UnitKey.IsNone() && SeenKeys.Contains(Entry.UnitKey))
				{
					continue;
				}
				if (!FMath::IsFinite(Entry.LastSeenAge) || Entry.LastSeenAge > MaxAge || Entry.LastSeenLocation.ContainsNaN())
				{
					continue;
				}
				FKnownContact Contact;
				Contact.UnitKey = Entry.UnitKey;
				Contact.Location = Entry.LastSeenLocation;
				Contact.Age = Entry.LastSeenAge;
				Contact.bVisible = Entry.bCurrentlyVisible;
				OutContacts.Add(Contact);
			}
		}

		struct FFreshSummary
		{
			int32 Count = 0;
			float FreshnessAvg = 0.0f;
			FVector PrimaryLocation = FVector::ZeroVector;
			float NearestSquadDist = 0.0f;
			float LateralSum = 0.0f;
		};

		FFreshSummary SummarizeContacts(const FSquadSituation& Squad, const FContext& Context, const FVector& AxisDir)
		{
			FFreshSummary Summary;
			float TotalFreshness = 0.0f;
			float Nearest = TNumericLimits<float>::Max();
			float BestPick = -TNumericLimits<float>::Max();
			for (const FKnownContact& Contact : Context.Contacts)
			{
				if (!IsFreshContact(Contact, Context.MemorySeconds))
				{
					continue;
				}
				++Summary.Count;
				const float Freshness = Contact.bVisible ? 1.0f
					: FMath::Clamp(1.0f - Contact.Age / FMath::Max(0.01f, Context.MemorySeconds), 0.0f, 1.0f);
				TotalFreshness += Freshness;
				const float SquadDist = static_cast<float>(FVector::Dist2D(Squad.Centroid, Contact.Location));
				Nearest = FMath::Min(Nearest, SquadDist);
				const float ObjDist = Context.bHasObjective ? static_cast<float>(FVector::Dist2D(Context.ObjectiveCenter, Contact.Location)) : 0.0f;
				const float Lateral = AxisDir.X * (Contact.Location.Y - Squad.Centroid.Y) - AxisDir.Y * (Contact.Location.X - Squad.Centroid.X);
				Summary.LateralSum += Lateral * (0.5f + 0.5f * Freshness);
				const float PickScore = Freshness * 100.0f - ObjDist * 0.001f - SquadDist * 0.0005f;
				if (PickScore > BestPick)
				{
					BestPick = PickScore;
					Summary.PrimaryLocation = Contact.Location;
				}
			}
			if (Summary.Count > 0)
			{
				Summary.FreshnessAvg = TotalFreshness / static_cast<float>(Summary.Count);
				Summary.NearestSquadDist = Nearest;
			}
			return Summary;
		}

		float ClaimPenalty(const FCandidate& Candidate, const FSquadSituation& Squad, const TArray<FClaim>& Claims)
		{
			float Penalty = 0.0f;
			for (const FClaim& Claim : Claims)
			{
				if (Claim.GroupKey == Squad.GroupKey)
				{
					continue;
				}
				const float DestDist = static_cast<float>(FVector::Dist2D(Candidate.Desired, Claim.Destination));
				if (DestDist < ExclusionRadiusCm)
				{
					Penalty += (1.0f - DestDist / ExclusionRadiusCm) * 35.0f;
				}
				if (Candidate.Role == Claim.Role && DestDist < ExclusionRadiusCm * 2.0f)
				{
					Penalty += 12.0f * (1.0f - FMath::Min(1.0f, DestDist / (ExclusionRadiusCm * 2.0f)));
				}
				const float CentroidDist = static_cast<float>(FVector::Dist2D(Candidate.Desired, Claim.Centroid));
				if (CentroidDist < ExclusionRadiusCm)
				{
					Penalty += (1.0f - CentroidDist / ExclusionRadiusCm) * 15.0f;
				}
			}
			return FMath::Min(Penalty, 60.0f);
		}

		void EvaluateCandidates(const FSquadSituation& Squad, const FContext& Context, const TArray<FClaim>& Claims,
			TArray<FCandidate>& OutCandidates)
		{
			OutCandidates.Reset();
			const float Strength = FMath::Clamp(Squad.InitialAlive > 0 ? static_cast<float>(Squad.Alive) / static_cast<float>(Squad.InitialAlive) : 1.0f, 0.0f, 1.0f);
			const float MoraleN = FMath::Clamp(Squad.Morale / 100.0f, 0.0f, 1.0f);
			const float SupN = FMath::Clamp(Squad.Suppression / 100.0f, 0.0f, 1.0f);
			const bool bObjective = Context.bHasObjective && FMath::IsFinite(Context.ObjectiveRadius) && Context.ObjectiveRadius > 0.0f
				&& !Context.ObjectiveCenter.ContainsNaN();
			const float DistObj = bObjective ? static_cast<float>(FVector::Dist2D(Squad.Centroid, Context.ObjectiveCenter)) : 0.0f;
			const float Closeness = bObjective ? FMath::Clamp(1.0f - DistObj / 6500.0f, 0.0f, 1.0f) : 0.0f;
			FVector AxisToObjective = FVector(1.0, 0.0, 0.0);
			if (bObjective)
			{
				AxisToObjective = Context.ObjectiveCenter - Squad.Centroid;
				AxisToObjective.Z = 0.0;
				AxisToObjective = AxisToObjective.GetSafeNormal();
				if (AxisToObjective.IsNearlyZero())
				{
					AxisToObjective = FVector(1.0, 0.0, 0.0);
				}
			}
			const FFreshSummary Fresh = SummarizeContacts(Squad, Context, AxisToObjective);
			auto ApplyClaims = [&](FCandidate& Candidate)
			{
				Candidate.Score -= ClaimPenalty(Candidate, Squad, Claims);
				OutCandidates.Add(Candidate);
			};

			// Hold: public objective edge on the squad's side; defensive value rises with damage/pressure.
			{
				FCandidate Candidate;
				Candidate.Role = ERole::Hold;
				if (bObjective)
				{
					FVector Dir = Squad.Centroid - Context.ObjectiveCenter;
					Dir.Z = 0.0;
					Dir = Dir.GetSafeNormal();
					if (Dir.IsNearlyZero()) { Dir = FVector(1.0, 0.0, 0.0); }
					Candidate.Desired = Context.ObjectiveCenter + Dir * (Context.ObjectiveRadius * 0.45f);
					Candidate.Desired.Z = 0.0;
					Candidate.Score = 40.0f + 20.0f * Closeness + 25.0f * (1.0f - Strength) + 20.0f * (1.0f - MoraleN) + 20.0f * SupN;
					Candidate.Reason = FName(TEXT("hold_objective"));
				}
				else
				{
					Candidate.Desired = Squad.Centroid;
					Candidate.Score = 0.0f;
					Candidate.Reason = FName(TEXT("no_objective"));
				}
				ApplyClaims(Candidate);
			}

			// Support: stand off a fresh known contact on the squad's side within pulse-combat reach.
			{
				FCandidate Candidate;
				Candidate.Role = ERole::Support;
				if (Fresh.Count > 0)
				{
					FVector Away = Squad.Centroid - Fresh.PrimaryLocation;
					Away.Z = 0.0;
					Away = Away.GetSafeNormal();
					if (Away.IsNearlyZero()) { Away = FVector(1.0, 0.0, 0.0); }
					Candidate.Desired = Fresh.PrimaryLocation + Away * 850.0f;
					Candidate.Desired.Z = 0.0;
					const float Proximity = FMath::Clamp(1.0f - Fresh.NearestSquadDist / 6000.0f, 0.0f, 1.0f);
					Candidate.Score = 20.0f + 20.0f * Proximity + 15.0f * Strength + 10.0f * (1.0f - SupN) + 5.0f * MoraleN + 10.0f * Fresh.FreshnessAvg;
					Candidate.Reason = FName(TEXT("support_contact"));
				}
				else
				{
					Candidate.Desired = Squad.Centroid;
					Candidate.Score = 20.0f + 15.0f * Strength + 10.0f * (1.0f - SupN) + 5.0f * MoraleN - 20.0f;
					Candidate.Reason = FName(TEXT("support_no_contact"));
				}
				ApplyClaims(Candidate);
			}

			// Flank: two landing points relative to target + engagement axis, side chosen away from fresh contacts.
			FVector FlankTarget = FVector::ZeroVector;
			bool bHasFlankTarget = false;
			FVector Axis = AxisToObjective;
			if (bObjective)
			{
				FlankTarget = Context.ObjectiveCenter;
				bHasFlankTarget = true;
			}
			else if (Fresh.Count > 0)
			{
				FlankTarget = Fresh.PrimaryLocation;
				bHasFlankTarget = true;
				Axis = FlankTarget - Squad.Centroid;
				Axis.Z = 0.0;
				Axis = Axis.GetSafeNormal();
				if (Axis.IsNearlyZero()) { Axis = FVector(1.0, 0.0, 0.0); }
			}
			const FVector Perp(-Axis.Y, Axis.X, 0.0);
			const float FlankDist = bObjective ? FMath::Max(300.0f, Context.ObjectiveRadius + 420.0f) : 700.0f;
			int32 OppositeSide = 0;
			if (Fresh.Count > 0)
			{
				if (Fresh.LateralSum > 150.0f) { OppositeSide = -1; }
				else if (Fresh.LateralSum < -150.0f) { OppositeSide = 1; }
			}
			for (int32 Side = 1; Side >= -1; Side -= 2)
			{
				FCandidate Candidate;
				Candidate.Role = ERole::Flank;
				Candidate.Side = Side;
				if (bHasFlankTarget)
				{
					Candidate.Desired = FlankTarget + Perp * (static_cast<float>(Side) * FlankDist);
					Candidate.Desired.Z = 0.0;
					Candidate.Score = 30.0f + 20.0f * Strength + 10.0f * MoraleN - 15.0f * SupN
						+ (Fresh.Count > 0 ? (15.0f + 10.0f * Fresh.FreshnessAvg) : -25.0f);
					if (Fresh.Count > 0 && OppositeSide != 0 && Side == OppositeSide) { Candidate.Score += 8.0f; }
					if (!bObjective) { Candidate.Score -= 5.0f; }
					Candidate.Reason = FName(TEXT("flank_side"));
				}
				else
				{
					Candidate.Desired = Squad.Centroid;
					Candidate.Score = 0.0f;
					Candidate.Reason = FName(TEXT("no_target"));
				}
				ApplyClaims(Candidate);
			}

			// Standby: stay put when broken/suppressed or blind and not needed.
			{
				FCandidate Candidate;
				Candidate.Role = ERole::Standby;
				Candidate.Desired = Squad.Centroid;
				Candidate.Desired.Z = 0.0;
				Candidate.Score = 15.0f + 30.0f * (1.0f - Strength) + 25.0f * SupN + 25.0f * (1.0f - MoraleN) + (Fresh.Count == 0 ? 6.0f : 0.0f);
				Candidate.Reason = FName(TEXT("standby"));
				ApplyClaims(Candidate);
			}
		}

		FCandidate PickBestCandidate(const TArray<FCandidate>& Candidates)
		{
			FCandidate Best;
			bool bHasBest = false;
			for (const FCandidate& Candidate : Candidates)
			{
				if (!bHasBest || Candidate.Score > Best.Score + 0.001f)
				{
					Best = Candidate;
					bHasBest = true;
				}
			}
			return Best;
		}

		const FCandidate* FindMatchingCandidate(const TArray<FCandidate>& Candidates, ERole Role, const FVector& Desired)
		{
			const FCandidate* Best = nullptr;
			float BestDist = TNumericLimits<float>::Max();
			for (const FCandidate& Candidate : Candidates)
			{
				if (Candidate.Role != Role)
				{
					continue;
				}
				const float Dist = static_cast<float>(FVector::Dist2D(Candidate.Desired, Desired));
				if (Dist < BestDist)
				{
					BestDist = Dist;
					Best = &Candidate;
				}
			}
			return Best;
		}

		// Greedy situational assignment: initiative order follows top situational score, group key only breaks exact ties.
		void PlanAssignments(const TArray<FSquadSituation>& Squads, const FContext& Context, const TArray<FClaim>& SeedClaims,
			TArray<FDecision>& OutDecisions, TArray<TArray<FCandidate>>* OutCandidateLists = nullptr)
		{
			OutDecisions.Reset();
			if (OutCandidateLists) { OutCandidateLists->Reset(); }
			if (Squads.Num() == 0)
			{
				return;
			}
			const TArray<FClaim> EmptyClaims;
			TArray<float> RawBest;
			RawBest.SetNumZeroed(Squads.Num());
			TArray<int32> Order;
			Order.Reserve(Squads.Num());
			TArray<FCandidate> Scratch;
			for (int32 Index = 0; Index < Squads.Num(); ++Index)
			{
				EvaluateCandidates(Squads[Index], Context, EmptyClaims, Scratch);
				RawBest[Index] = PickBestCandidate(Scratch).Score;
				Order.Add(Index);
			}
			Order.Sort([&](int32 A, int32 B)
			{
				if (!FMath::IsNearlyEqual(RawBest[A], RawBest[B], 0.001f))
				{
					return RawBest[A] > RawBest[B];
				}
				return Squads[A].GroupKey.ToString() < Squads[B].GroupKey.ToString();
			});
			TArray<FClaim> Claims = SeedClaims;
			OutDecisions.SetNum(Squads.Num());
			if (OutCandidateLists) { OutCandidateLists->SetNum(Squads.Num()); }
			for (const int32 Index : Order)
			{
				EvaluateCandidates(Squads[Index], Context, Claims, Scratch);
				const FCandidate Best = PickBestCandidate(Scratch);
				FDecision Decision;
				Decision.GroupKey = Squads[Index].GroupKey;
				Decision.Role = Best.Role;
				Decision.Score = Best.Score;
				Decision.Desired = Best.Desired;
				Decision.Side = Best.Side;
				Decision.Reason = Best.Reason;
				OutDecisions[Index] = Decision;
				if (OutCandidateLists) { (*OutCandidateLists)[Index] = Scratch; }
				FClaim Claim;
				Claim.GroupKey = Squads[Index].GroupKey;
				Claim.Role = Best.Role;
				Claim.Destination = Best.Desired;
				Claim.Centroid = Squads[Index].Centroid;
				Claims.Add(Claim);
			}
		}

		enum class ESwitchResult : uint8 { Initial, KeepSame, KeepDebounce, Switch };

		const TCHAR* SwitchResultName(ESwitchResult Result)
		{
			switch (Result)
			{
			case ESwitchResult::Initial: return TEXT("initial");
			case ESwitchResult::KeepSame: return TEXT("keep_same");
			case ESwitchResult::KeepDebounce: return TEXT("keep_debounce");
			case ESwitchResult::Switch: return TEXT("switch");
			default: return TEXT("none");
			}
		}

		struct FDebounceMemory
		{
			bool bHasDecision = false;
			ERole Role = ERole::Standby;
			FVector Desired = FVector::ZeroVector;
			float CurrentScore = 0.0f;
			float LastChangeTime = -10000.0f;
			bool bCurrentRouteInvalid = false;
		};

		struct FDebounceParams
		{
			float MinDwellSeconds = SwitchDwellSeconds;
			float SwitchMargin = SwitchScoreMargin;
			float DestinationTolerance = DestinationToleranceCm;
			float SideSwitchMargin = SideSwitchScoreMargin;
		};

		ESwitchResult ApplyDecisionDebounce(FDebounceMemory& Memory, const FCandidate& Recommended, float CurrentRoleScoreNow,
			float Now, const FDebounceParams& Params, ERole& OutRole, FVector& OutDesired, float& OutScore)
		{
			if (!Memory.bHasDecision)
			{
				Memory.bHasDecision = true;
				Memory.Role = Recommended.Role;
				Memory.Desired = Recommended.Desired;
				Memory.CurrentScore = Recommended.Score;
				Memory.LastChangeTime = Now;
				OutRole = Memory.Role; OutDesired = Memory.Desired; OutScore = Memory.CurrentScore;
				return ESwitchResult::Initial;
			}
			const bool bSameRole = Memory.Role == Recommended.Role;
			const bool bSamePlace = bSameRole && FVector::Dist2D(Memory.Desired, Recommended.Desired) <= FMath::Max(0.0f, Params.DestinationTolerance);
			if (bSameRole && bSamePlace)
			{
				Memory.CurrentScore = Recommended.Score;
				OutRole = Memory.Role; OutDesired = Memory.Desired; OutScore = Memory.CurrentScore;
				return ESwitchResult::KeepSame;
			}
			if ((Now - Memory.LastChangeTime) < FMath::Max(0.0f, Params.MinDwellSeconds))
			{
				OutRole = Memory.Role; OutDesired = Memory.Desired; OutScore = CurrentRoleScoreNow;
				return ESwitchResult::KeepDebounce;
			}
			const bool bRoleChanged = Recommended.Role != Memory.Role;
			if (bRoleChanged && Recommended.Score < CurrentRoleScoreNow + FMath::Max(0.0f, Params.SwitchMargin))
			{
				OutRole = Memory.Role; OutDesired = Memory.Desired; OutScore = CurrentRoleScoreNow;
				return ESwitchResult::KeepDebounce;
			}
			if (!bRoleChanged)
			{
				// Same role, different destination (e.g. flank side flip / shifted point): require a significant gain
				// or a failed current route; otherwise a marginal score wobble must not bounce the squad back and forth.
				const bool bSignificantGain = Recommended.Score >= CurrentRoleScoreNow + FMath::Max(0.0f, Params.SideSwitchMargin);
				if (!Memory.bCurrentRouteInvalid && !bSignificantGain)
				{
					OutRole = Memory.Role; OutDesired = Memory.Desired; OutScore = CurrentRoleScoreNow;
					return ESwitchResult::KeepDebounce;
				}
			}
			Memory.Role = Recommended.Role;
			Memory.Desired = Recommended.Desired;
			Memory.CurrentScore = Recommended.Score;
			Memory.LastChangeTime = Now;
			Memory.bCurrentRouteInvalid = false;
			OutRole = Memory.Role; OutDesired = Memory.Desired; OutScore = Memory.CurrentScore;
			return ESwitchResult::Switch;
		}

		FString CandidateScoresText(const TArray<FCandidate>& Candidates)
		{
			FString Text;
			for (const FCandidate& Candidate : Candidates)
			{
				if (!Text.IsEmpty()) { Text += TEXT(","); }
				FString Label(RoleName(Candidate.Role));
				if (Candidate.Role == ERole::Flank) { Label += Candidate.Side > 0 ? TEXT("L") : TEXT("R"); }
				Text += FString::Printf(TEXT("%s=%.1f"), *Label, Candidate.Score);
			}
			return Text;
		}

		bool IsPositionArrived(const FVector& Centroid, const FVector& Destination, float RadiusCm)
		{
			return FVector::Dist2D(Centroid, Destination) <= FMath::Max(0.0f, RadiusCm);
		}

		// Real arrival only: order result plus actual member centroid at the mission destination (never an intermediate waypoint).
		bool IsMissionArrival(bool bOrderResultArrived, const FVector& Centroid, const FVector& Destination, float RadiusCm, bool bIntermediateWaypoint)
		{
			return bOrderResultArrived && !bIntermediateWaypoint && IsPositionArrived(Centroid, Destination, RadiusCm);
		}

		int32 PruneFailureRecords(TArray<FP9SquadFailureRecord>& Records, float Now)
		{
			Records.RemoveAll([Now](const FP9SquadFailureRecord& Record)
			{
				return !FMath::IsFinite(Record.ExpiryTime) || Record.ExpiryTime <= Now || Record.Location.ContainsNaN();
			});
			return Records.Num();
		}

		void AddFailureRecord(TArray<FP9SquadFailureRecord>& Records, const FVector& Location, float Now)
		{
			if (Location.ContainsNaN())
			{
				return;
			}
			for (FP9SquadFailureRecord& Record : Records)
			{
				if (FVector::Dist2D(Record.Location, Location) <= FailureExclusionRadiusCm)
				{
					Record.Location = Location;
					Record.ExpiryTime = Now + FailureCooldownSeconds;
					return;
				}
			}
			FP9SquadFailureRecord Record;
			Record.Location = Location;
			Record.ExpiryTime = Now + FailureCooldownSeconds;
			Records.Add(Record);
			while (Records.Num() > MaxFailureRecords)
			{
				Records.RemoveAt(0);
			}
		}

		bool IsFailureExcluded(const TArray<FP9SquadFailureRecord>& Records, const FVector& Location, float Radius = FailureExclusionRadiusCm)
		{
			for (const FP9SquadFailureRecord& Record : Records)
			{
				if (FVector::Dist2D(Record.Location, Location) < Radius)
				{
					return true;
				}
			}
			return false;
		}

		struct FFailureDecision
		{
			bool bReleaseClaim = false;
			bool bStandby = false;
			bool bRouteInvalid = false;
			float BackoffSeconds = RetryBackoffSeconds;
		};

		FFailureDecision PlanFailureResponse(int32 ConsecutiveFailures)
		{
			FFailureDecision Decision;
			Decision.bReleaseClaim = true;
			Decision.bRouteInvalid = true;
			if (ConsecutiveFailures >= MaxConsecutiveFailures)
			{
				Decision.bStandby = true;
				Decision.BackoffSeconds = StandbyAfterFailuresSeconds;
			}
			else
			{
				Decision.BackoffSeconds = RetryBackoffSeconds;
			}
			return Decision;
		}
	}
}

#include "RTSGarrison.inl"
#include "RTSSupply.inl"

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
	ResetSupplyState();
	ResetP9State();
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
	ResetSupplyState();
	ResetP9State();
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
		Squad.bRetreatDoorPending = false;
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
	InitializeSupplyForScenario();
	ResetP9State();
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

bool URTSCombatSimulation::IsArmoredVehicleUnit(const FUnit& Unit) const
{
	const ARTSSelectionMember* Actor = Unit.Actor.Get();
	return Actor && Actor->IsArmoredVehicle();
}

bool URTSCombatSimulation::IsAntiArmorUnit(const FUnit& Unit) const
{
	const ARTSSelectionMember* Actor = Unit.Actor.Get();
	return Actor && Actor->IsAntiArmorInfantry();
}

int32 URTSCombatSimulation::CountAliveInfantry(ERTSCombatFaction Faction) const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.Faction != Faction || IsArmoredVehicleUnit(Unit))
		{
			continue;
		}
		++Count;
	}
	return Count;
}

int32 URTSCombatSimulation::CountAliveInfantryInGroup(FName GroupKey) const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.GroupKey != GroupKey || IsArmoredVehicleUnit(Unit))
		{
			continue;
		}
		++Count;
	}
	return Count;
}

void URTSCombatSimulation::UpdateVehicleTurrets()
{
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Unit = Units[Index];
		if (!Unit.bAlive)
		{
			continue;
		}
		ARTSSelectionMember* Actor = Unit.Actor.Get();
		if (!Actor || !Actor->IsArmoredVehicle())
		{
			continue;
		}
		bool bAimSet = false;
		if (!IsSquadRetreating(Unit.GroupKey) && Units.IsValidIndex(Unit.TargetIndex))
		{
			const FUnit& Target = Units[Unit.TargetIndex];
			const ARTSSelectionMember* TargetActor = Target.Actor.Get();
			if (Target.bAlive && Target.Faction != Unit.Faction && TargetActor && !TargetActor->IsActorBeingDestroyed()
				&& (!FogState.IsActive() || ComputeUnitVisibleTo(Unit.Faction, Unit.TargetIndex)))
			{
				Actor->SetTurretAimToWorldLocation(GetUnitAnchor(Unit.TargetIndex), false);
				bAimSet = true;
			}
		}
		if (!bAimSet && Actor->IsTurretAiming())
		{
			Actor->ClearTurretAim(false);
		}
	}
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
	// P6 closed-door fix: R (manual/auto) inside the outpost requests the existing door and defers the original
	// rally pathfinding until the door is fully open; waiting is not a failure and not a started retreat.
	CancelCoverDoorWait(Squad.GroupKey, TEXT("retreat"));
	if (IsCampaignOutpostDoorActive() && HasAliveMemberInsideCampaignOutpost(Squad.GroupKey))
	{
		RequestCampaignOutpostDoor(RTSGarrison::MakeDoorRequester(TEXT("Retreat"), Squad.GroupKey));
		if (!IsCampaignOutpostDoorFullyOpen())
		{
			Squad.bRetreatDoorPending = true;
			Squad.bManualRetreat = bManual;
			Squad.bRetreating = false;
			Squad.RetreatPhase = ERTSCombatRetreatPhase::None;
			Squad.RetreatCooldown = 0.0f;
			Squad.SafeSeconds = 0.0f;
			if (Squad.Faction == ERTSCombatFaction::Friendly)
			{
				UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Retreat phase=wait group=%s manual=%d door=%s alpha=%.2f t=%.2f"),
					*Squad.GroupKey.ToString(), bManual ? 1 : 0, RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, ElapsedSeconds);
			}
			return true;
		}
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
	if (Squad->bRetreatDoorPending)
	{
		Squad->bManualRetreat = true;
		RequestCampaignOutpostDoor(RTSGarrison::MakeDoorRequester(TEXT("Retreat"), GroupKey));
		return true;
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
			CancelRetreatDoorWait(Squad, TEXT("no_members"));
			if (Squad.bRetreating || Squad.RetreatPhase != ERTSCombatRetreatPhase::None)
			{
				Squad.bRetreating = false;
				Squad.RetreatPhase = ERTSCombatRetreatPhase::None;
				Squad.RetreatCooldown = 0.0f;
			}
			continue;
		}
		if (Squad.bRetreatDoorPending)
		{
			// Waiting is advanced only on non-frozen gameplay ticks (Tick returns earlier for pause/briefing/terminal).
			if (Squad.bRetreating)
			{
				CancelRetreatDoorWait(Squad, TEXT("retreat_started"));
			}
			else if (!IsCampaignOutpostDoorActive())
			{
				Squad.bRetreatDoorPending = false;
				const bool bManual = Squad.bManualRetreat;
				const bool bAttemptAccepted = BeginRetreatAttempt(Squad, bManual);
				if (Squad.Faction == ERTSCombatFaction::Friendly)
				{
					UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Retreat phase=proceed reason=no_door group=%s manual=%d accepted=%d started=%d attempts=%d failures=%d t=%.2f"),
						*Squad.GroupKey.ToString(), bManual ? 1 : 0, bAttemptAccepted ? 1 : 0, Squad.bRetreating ? 1 : 0,
						Squad.RetreatAttempts, Squad.RetreatFailures, ElapsedSeconds);
				}
				continue;
			}
			else if (!HasAliveMemberInsideCampaignOutpost(Squad.GroupKey))
			{
				Squad.bRetreatDoorPending = false;
				const bool bManual = Squad.bManualRetreat;
				const bool bAttemptAccepted = BeginRetreatAttempt(Squad, bManual);
				if (Squad.Faction == ERTSCombatFaction::Friendly)
				{
					UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Retreat phase=proceed reason=no_member_inside group=%s manual=%d accepted=%d started=%d attempts=%d failures=%d t=%.2f"),
						*Squad.GroupKey.ToString(), bManual ? 1 : 0, bAttemptAccepted ? 1 : 0, Squad.bRetreating ? 1 : 0,
						Squad.RetreatAttempts, Squad.RetreatFailures, ElapsedSeconds);
				}
				continue;
			}
			else
			{
				RequestCampaignOutpostDoor(RTSGarrison::MakeDoorRequester(TEXT("Retreat"), Squad.GroupKey));
				if (!IsCampaignOutpostDoorFullyOpen())
				{
					continue;
				}
				Squad.bRetreatDoorPending = false;
				const bool bManual = Squad.bManualRetreat;
				const bool bAttemptAccepted = BeginRetreatAttempt(Squad, bManual);
				if (Squad.Faction == ERTSCombatFaction::Friendly)
				{
					UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Retreat phase=proceed reason=door_open group=%s manual=%d accepted=%d started=%d attempts=%d failures=%d door=%s alpha=%.2f t=%.2f"),
						*Squad.GroupKey.ToString(), bManual ? 1 : 0, bAttemptAccepted ? 1 : 0, Squad.bRetreating ? 1 : 0,
						Squad.RetreatAttempts, Squad.RetreatFailures, RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, ElapsedSeconds);
				}
				continue;
			}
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
		CancelRetreatDoorWait(Squad, TEXT("terminal"));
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
	UpdateP9Acceptance(bAllowAcquire);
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
		const bool bAntiArmor = IsAntiArmorUnit(Unit);
		const bool bUnitVehicle = IsArmoredVehicleUnit(Unit);
		const bool bNeedsVisibility = FogState.IsActive() && (Unit.Faction == ERTSCombatFaction::Enemy || bAntiArmor || bUnitVehicle);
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
				&& (!bNeedsVisibility || ComputeUnitVisibleTo(Unit.Faction, Unit.TargetIndex))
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
		int32 NearestVisibleVehicle = INDEX_NONE;
		double NearestInRangeDist = TNumericLimits<double>::Max();
		double NearestVisibleDist = TNumericLimits<double>::Max();
		double NearestVisibleVehicleDist = TNumericLimits<double>::Max();
		for (int32 Other = 0; Other < Units.Num(); ++Other)
		{
			const FUnit& Enemy = Units[Other];
			if (Enemy.Faction == Unit.Faction)
			{
				continue;
			}
			if (Unit.Faction == ERTSCombatFaction::Enemy && FogState.IsActive())
			{
				// Never read a hidden opponent's state or location while acquiring.
				if (!ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, Other))
				{
					continue;
				}
			}
			else if (Unit.Faction != ERTSCombatFaction::Enemy && bNeedsVisibility)
			{
				// P8 friendly anti-armor/vehicle units only engage actually visible contacts.
				if (!ComputeUnitVisibleTo(Unit.Faction, Other))
				{
					continue;
				}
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
			const bool bEnemyLos = HasLineOfSightBetween(Index, Other);
			if (bEnemyLos && Dist < NearestVisibleDist)
			{
				NearestVisibleDist = Dist;
				NearestVisible = Other;
			}
			if (bEnemyLos && IsArmoredVehicleUnit(Enemy) && Dist < NearestVisibleVehicleDist)
			{
				NearestVisibleVehicleDist = Dist;
				NearestVisibleVehicle = Other;
			}
		}
		Unit.OccludedThreatKey = (NearestInRange != INDEX_NONE && NearestVisible == INDEX_NONE)
			? Units[NearestInRange].UnitKey : NAME_None;
		Unit.bTargetOccluded = !Unit.OccludedThreatKey.IsNone() && Unit.TargetIndex == INDEX_NONE;
		if (bAntiArmor && bAllowAcquire && !bWithdrawing && !bHasForcedEnemy && NearestVisibleVehicle != INDEX_NONE
			&& Units.IsValidIndex(Unit.TargetIndex) && !IsArmoredVehicleUnit(Units[Unit.TargetIndex]))
		{
			// Anti-armor infantry prioritizes an actually visible legal armored vehicle over infantry.
			Unit.TargetIndex = NearestVisibleVehicle;
			EmitEvent(ERTSCombatEventType::TargetAcquired, Unit.UnitKey, Units[NearestVisibleVehicle].UnitKey,
				static_cast<float>(NearestVisibleVehicleDist), TEXT("Anti-armor switched to visible vehicle"));
		}
		if (bHasForcedEnemy)
		{
			// Designated target is exclusive while the attack order is active.
		}
		else if (bAllowAcquire && !bWithdrawing && Unit.TargetIndex == INDEX_NONE && (NearestVisible != INDEX_NONE || NearestVisibleVehicle != INDEX_NONE))
		{
			const int32 Acquired = (bAntiArmor && NearestVisibleVehicle != INDEX_NONE) ? NearestVisibleVehicle : NearestVisible;
			if (Acquired != INDEX_NONE)
			{
				Unit.TargetIndex = Acquired;
				EmitEvent(ERTSCombatEventType::TargetAcquired, Unit.UnitKey, Units[Acquired].UnitKey,
					static_cast<float>(Acquired == NearestVisibleVehicle ? NearestVisibleVehicleDist : NearestVisibleDist),
					Acquired == NearestVisibleVehicle ? TEXT("Anti-armor acquired visible vehicle") : TEXT("Acquired visible enemy"));
			}
		}
		// P9: a trusted G7 armored vehicle prefers the coordinated G2 support target while it stays locally legal.
		if (bAllowAcquire && !bWithdrawing && Unit.Faction == ERTSCombatFaction::Enemy
			&& Unit.GroupKey == CombatGroupG7Id && IsArmoredVehicleUnit(Unit))
		{
			ApplyP9ToTrustedG7Unit(Index);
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
	const FUnit& Target = Units[TargetIndex];
	const bool bAttackerVehicle = IsArmoredVehicleUnit(Attacker);
	const bool bAttackerAntiArmor = IsAntiArmorUnit(Attacker);
	const bool bTargetVehicle = IsArmoredVehicleUnit(Target);
	const bool bP9SelectedShot = RTSP9::IsP9SelectedSupportShot(bAttackerVehicle,
		Attacker.Faction == ERTSCombatFaction::Enemy && Attacker.GroupKey == CombatGroupG7Id,
		Attacker.bP9SelectedTarget, P9.bAccepted, P9.AcceptedTargetKey, Units[TargetIndex].UnitKey);
	// P8 special attacks (vehicle gun, anti-armor rocket vs armored vehicle) use Lab reload only; original pulses keep energy.
	const bool bP8Special = bAttackerVehicle || (bAttackerAntiArmor && bTargetVehicle);
	if (Attacker.FireCooldown > 0.0f || (!bP8Special && Attacker.Energy < EnergyCostPerPulse))
	{
		return;
	}
	if (FogState.IsActive() && Attacker.Faction == ERTSCombatFaction::Enemy
		&& !ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, TargetIndex))
	{
		return;
	}
	// P8 friendly units never fire at contacts hidden by the fog layer.
	if (FogState.IsActive() && Attacker.Faction != ERTSCombatFaction::Enemy && (bAttackerVehicle || bAttackerAntiArmor)
		&& !ComputeUnitVisibleTo(Attacker.Faction, TargetIndex))
	{
		return;
	}
	const RTSAI::FSingleUnitFireCheck FireCheck = RTSAI::EvaluateSingleUnitFire(
		Attacker.bAlive, IsSquadRetreating(Attacker.GroupKey), Units.IsValidIndex(TargetIndex), Target.bAlive,
		Target.Faction != Attacker.Faction, static_cast<float>(FVector::Dist(Attacker.LastLocation, Target.LastLocation)),
		CombatRange, HasLineOfSightBetween(AttackerIndex, TargetIndex));
	if (!FireCheck.bLegal)
	{
		return;
	}

	if (bP8Special)
	{
		ARTSSelectionMember* AttackerActor = Attacker.Actor.Get();
		const ARTSSelectionMember* TargetActor = Target.Actor.Get();
		if (!AttackerActor || !TargetActor)
		{
			return;
		}
		if (bAttackerVehicle)
		{
			if (bP9SelectedShot)
			{
				++P9.SupportFireAttempts;
			}
			// Independent turret must finish tracking before the round is released (same 1 degree lock as the lab).
			const FVector AimPoint = GetUnitAnchor(TargetIndex);
			const FVector Loc = AttackerActor->GetActorLocation();
			const FVector To = AimPoint - Loc;
			const float DistXY = FVector2D(To.X, To.Y).Size();
			if (DistXY > 1.0f)
			{
				const float DesiredYaw = FMath::UnwindDegrees(FMath::RadiansToDegrees(FMath::Atan2(To.Y, To.X)));
				const float YawErr = FMath::Abs(FMath::FindDeltaAngleDegrees(AttackerActor->GetTurretYawWorld(), DesiredYaw));
				const float DesiredPitch = FMath::Clamp(FMath::RadiansToDegrees(FMath::Atan2(AimPoint.Z - (Loc.Z + 176.0f), FMath::Max(DistXY, 1.0f))), -14.0f, 8.0f);
				const float PitchErr = FMath::Abs(DesiredPitch - AttackerActor->GetBarrelPitch());
				if (YawErr > P8AimToleranceDeg || PitchErr > P8AimToleranceDeg)
				{
					return;
				}
			}
		}
		// Reuse the original shared P8 directional armor rule (same function as the lab), with real positions/facing.
		const FVector AttackerLoc = AttackerActor->GetActorLocation();
		const FVector TargetLoc = TargetActor->GetActorLocation();
		const FVector ShooterPos = bAttackerVehicle ? AttackerActor->GetMuzzleWorldLocation() : AttackerLoc;
		const FVector2D Shooter2D(ShooterPos.X, ShooterPos.Y);
		const FVector2D Target2D(TargetLoc.X, TargetLoc.Y);
		const float TargetHullYaw = TargetActor->GetHullYawWorld();
		const float TargetYawDeg = bTargetVehicle ? TargetHullYaw : TargetActor->GetActorRotation().Yaw;
		const FP8ArmorOutcome ArmorResult = ARTSVehicleLabGameMode::EvaluateArmor(Target2D, TargetYawDeg, Shooter2D, bTargetVehicle);
		float HealthBefore = 0.0f;
		if (Units.IsValidIndex(TargetIndex))
		{
			HealthBefore = Units[TargetIndex].Health;
		}
		Attacker.FireCooldown = bAttackerVehicle ? ARTSVehicleLabGameMode::VehicleReloadSeconds : ARTSVehicleLabGameMode::SquadReloadSeconds;
		++Attacker.ShotsFired;
		++TotalShotsFired;
		AttackerActor->NotifyCombatShot();
		EmitEvent(ERTSCombatEventType::FirePulse, Attacker.UnitKey, Units[TargetIndex].UnitKey, ArmorResult.Damage,
			FString::Printf(TEXT("P8 fire zone=%s obliquity=%.1f armor=%.1f %s dmg=%.0f"),
				*ArmorResult.ZoneLabel, ArmorResult.ObliquityDeg, ArmorResult.EffectiveArmor, *ArmorResult.ResultLabel, ArmorResult.Damage));
		float Applied = 0.0f;
		if (ArmorResult.bPenetrated && ArmorResult.Damage > 0.0f && Units.IsValidIndex(TargetIndex) && Units[TargetIndex].bAlive)
		{
			Applied = ApplyDamage(TargetIndex, ArmorResult.Damage, AttackerIndex);
		}
		const float HealthAfter = Units.IsValidIndex(TargetIndex) ? Units[TargetIndex].Health : 0.0f;
		UE_LOG(LogTemp, Warning, TEXT("[P8Combat] Fire shooter=%s role=%s target=%s role=%s zone=%s obliquity=%.1f armor=%.1f pen=%d dmg=%.0f applied=%.0f hp=%.1f->%.1f shooterPos=(%.0f,%.0f) targetPos=(%.0f,%.0f) shooterYaw=%.1f targetYaw=%.1f targetHullYaw=%.1f"),
			*Attacker.UnitKey.ToString(), bAttackerVehicle ? TEXT("ArmoredVehicle") : TEXT("AntiArmorInfantry"),
			*Units[TargetIndex].UnitKey.ToString(), bTargetVehicle ? TEXT("ArmoredVehicle") : TEXT("Infantry"),
			*ArmorResult.ZoneLabel, ArmorResult.ObliquityDeg, ArmorResult.EffectiveArmor, ArmorResult.bPenetrated ? 1 : 0, ArmorResult.Damage, Applied,
			HealthBefore, HealthAfter, Shooter2D.X, Shooter2D.Y, Target2D.X, Target2D.Y,
			AttackerActor->GetActorRotation().Yaw, TargetYawDeg, TargetHullYaw);
		if (bP9SelectedShot)
		{
			const bool bTargetDied = !Units[TargetIndex].bAlive;
			++P9.SupportShots;
			P9.LastFireTargetKey = Units[TargetIndex].UnitKey;
			P9.LastFireTime = ElapsedSeconds;
			P9.LastFireDamage = Applied;
			if (Applied > 0.0f) { ++P9.SupportHits; P9.SupportDamageApplied += Applied; }
			if (bTargetDied) { ++P9.SupportKills; }
			UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f fire shooter=%s target=%s zone=%s pen=%d dmg=%.0f applied=%.0f hp=%.1f->%.1f kill=%d attempts=%d shots=%d hits=%d"),
				ElapsedSeconds, *Attacker.UnitKey.ToString(), *Units[TargetIndex].UnitKey.ToString(), *ArmorResult.ZoneLabel,
				ArmorResult.bPenetrated ? 1 : 0, ArmorResult.Damage, Applied, HealthBefore, HealthAfter, bTargetDied ? 1 : 0,
				P9.SupportFireAttempts, P9.SupportShots, P9.SupportHits);
		}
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
	if (bTargetVehicle)
	{
		// Ordinary infantry energy pulses are not anti-armor rounds and cannot damage armored vehicles.
		EmitEvent(ERTSCombatEventType::FirePulse, Attacker.UnitKey, Units[TargetIndex].UnitKey, 0.0f,
			TEXT("Ordinary pulse ineffective against armored vehicle"));
	}
	else
	{
		const FString PulseText = FString::Printf(TEXT("Energy pulse fired energy=%.1f"), Attacker.Energy);
		EmitEvent(ERTSCombatEventType::FirePulse, Attacker.UnitKey, Units[TargetIndex].UnitKey, PulseDamage, PulseText);
	}
	if (Attacker.Energy < EnergyCostPerPulse && !Attacker.bRecharging)
	{
		Attacker.bRecharging = true;
		++RechargeStarts;
		EmitEvent(ERTSCombatEventType::EnergyDepleted, Attacker.UnitKey, NAME_None, Attacker.Energy,
			TEXT("Energy below pulse cost; recharging"));
	}
	if (!bTargetVehicle)
	{
		ApplyDamage(TargetIndex, PulseDamage, AttackerIndex);
	}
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
	if (P9.bRequestActive || P9.bAccepted)
	{
		++P9.OtherReleases;
		P9Release(TEXT("terminal"), true);
	}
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
	// P8: win/loss follows the original infantry elimination flow; a lone surviving vehicle never fakes a victory
	// and an enemy vehicle is never substituted for enemy infantry.
	const int32 FriendlyAlive = CountAliveInfantry(ERTSCombatFaction::Friendly);
	const int32 EnemyAlive = CountAliveInfantry(ERTSCombatFaction::Enemy);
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
		// P8: only infantry can hold/contest capture zones; vehicles never substitute for infantry.
		if (Actor->IsArmoredVehicle())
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
		// P8: evacuation presence counts infantry only; vehicles never count toward evacuation.
		if (Actor->IsArmoredVehicle())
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
	const int32 FriendlyAlive = CountAliveInfantry(ERTSCombatFaction::Friendly);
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
	const int32 FriendlyAlive = CountAliveInfantry(ERTSCombatFaction::Friendly);
	const int32 EnemyAlive = CountAliveInfantry(ERTSCombatFaction::Enemy);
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
	if (IsArmoredVehicleUnit(Unit))
	{
		return false;
	}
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
	// P8: armored vehicles never occupy cover or gain cover protection.
	if (IsArmoredVehicleUnit(Target))
	{
		return;
	}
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
	if (!Squad || (!bEnemyAI && Squad->Faction != ERTSCombatFaction::Friendly) || CountAliveInSquad(GroupKey) <= 0 || Squad->bRetreating || Squad->bRetreatDoorPending || IsSquadRetreating(GroupKey))
	{
		return false;
	}
	// P8: vehicles cannot occupy cover; only groups with living infantry are eligible.
	if (CountAliveInfantryInGroup(GroupKey) <= 0)
	{
		return false;
	}
	// P6 indoor C is two-stage: first issue a real Move order to the verified west exit point (same as B leave),
	// wait until that exact Move sequence arrives with nobody still physically inside and no replacement/queued
	// successor, then run the original cover selection once preserving PreferredSegmentId.
	if (!bEnemyAI && IsCampaignOutpostDoorActive() && HasAliveMemberInsideCampaignOutpost(GroupKey))
	{
		URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>();
		if (!Movement)
		{
			return false;
		}
		if (FGarrisonCoverWait* ExistingWait = Garrison.DoorCoverWait.Find(GroupKey))
		{
			if (!PreferredSegmentId.IsNone())
			{
				ExistingWait->PreferredSegmentId = PreferredSegmentId;
			}
			UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Cover phase=wait group=%s preferred=%s seq=%llu door=%s alpha=%.2f t=%.2f"),
				*GroupKey.ToString(), ExistingWait->PreferredSegmentId.IsNone() ? TEXT("auto") : *ExistingWait->PreferredSegmentId.ToString(),
				static_cast<unsigned long long>(ExistingWait->LeaveSequence),
				RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, ElapsedSeconds);
			return true;
		}
		FRTSSquadOrder LeaveOrder;
		LeaveOrder.Type = ERTSSquadOrderType::Move;
		LeaveOrder.Source = ERTSSquadOrderSource::Player;
		LeaveOrder.Destination = Garrison.ExitLocation;
		LeaveOrder.Formation = ERTSFormation::Compact;
		const FRTSSquadFeedback Feedback = Movement->SubmitOrder(GroupKey, LeaveOrder);
		if (Feedback.Result != ERTSSquadOrderResult::Accepted)
		{
			UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Cover phase=leave_rejected group=%s preferred=%s result=%s t=%.2f"),
				*GroupKey.ToString(), PreferredSegmentId.IsNone() ? TEXT("auto") : *PreferredSegmentId.ToString(),
				SquadOrderResultName(Feedback.Result), ElapsedSeconds);
			return false;
		}
		FGarrisonCoverWait Wait;
		Wait.PreferredSegmentId = PreferredSegmentId;
		Wait.LeaveSequence = Feedback.Sequence;
		Garrison.DoorCoverWait.Add(GroupKey, Wait);
		UE_LOG(LogTemp, Display, TEXT("[P6DoorOrder] kind=Cover phase=leave group=%s preferred=%s seq=%llu dest=(%.0f,%.0f,%.0f) door=%s alpha=%.2f t=%.2f"),
			*GroupKey.ToString(), PreferredSegmentId.IsNone() ? TEXT("auto") : *PreferredSegmentId.ToString(),
			static_cast<unsigned long long>(Feedback.Sequence), Garrison.ExitLocation.X, Garrison.ExitLocation.Y, Garrison.ExitLocation.Z,
			RTSGarrison::DoorPhaseLabel(Garrison.DoorPhase), Garrison.DoorAlpha, ElapsedSeconds);
		return true;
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
		if (!Unit.bAlive || Unit.GroupKey != GroupKey || IsArmoredVehicleUnit(Unit))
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
			// P6 door linkage for cover movement (not driven by squad movement orders): keep the west door requested
			// while moving across the outpost boundary until the member has left.
			if (IsCampaignOutpostDoorActive())
			{
				const bool bNowInside = IsPointInsideCampaignOutpost(Current);
				const bool bSlotInside = IsPointInsideCampaignOutpost(Unit.CoverSlotLocation);
				if (bNowInside != bSlotInside)
				{
					RequestCampaignOutpostDoor(RTSGarrison::MakeDoorRequester(TEXT("CoverMove"), Unit.GroupKey));
				}
			}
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

// P9-specific destination check: reuses the original ring/slot/centroid-path algorithm, then spends a bounded
// path-check budget on real member positions -> real formation slots, and falls back to a reachable intermediate point.
bool URTSCombatSimulation::FindP9MoveDestination(FName GroupKey, const FVector& Desired, const FVector& Centroid, int32 AliveCount,
	const TArray<FVector>& AvoidLocations, float AvoidRadius,
	const TArray<FP9SquadFailureRecord>& FailureRecords, float FailureRadius,
	int32 PathCheckBudget, FVector& OutDestination, bool& bOutIntermediate, int32& OutPathChecks) const
{
	bOutIntermediate = false;
	OutPathChecks = 0;
	UWorld* World = const_cast<UWorld*>(GetWorld());
	if (!World || AliveCount <= 0 || PathCheckBudget <= 0)
	{
		return false;
	}
	TArray<FVector> MemberLocations;
	MemberLocations.Reserve(AliveCount);
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Enemy && Unit.GroupKey == GroupKey && !IsArmoredVehicleUnit(Unit))
		{
			MemberLocations.Add(Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation);
		}
	}
	if (MemberLocations.Num() <= 0)
	{
		return false;
	}
	const int32 MemberCount = MemberLocations.Num();
	int32 Budget = FMath::Max(0, PathCheckBudget);
	const int32 NeededPerCandidate = 1 + FMath::Min(MemberCount, RTSP9Tactics::MaxMembersPathChecked);
	const auto IsExcludedPoint = [&](const FVector& Point) -> bool
	{
		for (const FVector& Avoid : AvoidLocations)
		{
			if (FVector::Dist2D(Point, Avoid) < AvoidRadius)
			{
				return true;
			}
		}
		for (const FP9SquadFailureRecord& Failure : FailureRecords)
		{
			if (FVector::Dist2D(Point, Failure.Location) < FailureRadius)
			{
				return true;
			}
		}
		return false;
	};
	auto ValidateFormationAt = [&](const FVector& Ground, TArray<FVector>* OutCentroidPath) -> bool
	{
		if (Budget < NeededPerCandidate)
		{
			return false;
		}
		if (FMath::Abs(Ground.X) > 8600.0 || FMath::Abs(Ground.Y) > 7100.0 || IsExcludedPoint(Ground))
		{
			return false;
		}
		FVector Facing = Ground - Centroid;
		Facing.Z = 0.0;
		Facing = Facing.GetSafeNormal2D();
		if (Facing.IsNearlyZero())
		{
			Facing = FVector::ForwardVector;
		}
		const TArray<FVector> Slots = FRTSFormationPlanner::MakeSlots(ERTSFormation::Loose, MemberCount, Ground, Facing);
		if (Slots.Num() != MemberCount)
		{
			return false;
		}
		TArray<FVector> SlotGrounds;
		SlotGrounds.Reserve(MemberCount);
		for (const FVector& Slot : Slots)
		{
			FVector SlotGround = FVector::ZeroVector;
			if (FMath::Abs(Slot.X) > 8800.0 || FMath::Abs(Slot.Y) > 7300.0
				|| !FRTSFormationPlanner::ProjectGround(*World, FVector(Slot.X, Slot.Y, Ground.Z + 20.0), 90.0, SlotGround)
				|| !FRTSFormationPlanner::IsClear(*World, SlotGround)
				|| FMath::Abs(SlotGround.Z - Ground.Z) > FRTSFormationPlanner::MaxStep
				|| IsExcludedPoint(SlotGround))
			{
				return false;
			}
			SlotGrounds.Add(SlotGround);
		}
		if (Budget <= 0)
		{
			return false;
		}
		TArray<FVector> Path;
		--Budget;
		++OutPathChecks;
		if (!FRTSFormationPlanner::FindPath(*World, Centroid, Ground, Path) || Path.IsEmpty())
		{
			return false;
		}
		if (OutCentroidPath)
		{
			*OutCentroidPath = Path;
		}
		struct FAssignPair
		{
			double DistSq = 0.0;
			int32 Member = 0;
			int32 Slot = 0;
		};
		TArray<FAssignPair> Pairs;
		Pairs.Reserve(MemberCount * MemberCount);
		for (int32 M = 0; M < MemberCount; ++M)
		{
			for (int32 S = 0; S < MemberCount; ++S)
			{
				FAssignPair Pair;
				Pair.DistSq = FVector::DistSquared2D(MemberLocations[M], SlotGrounds[S]);
				Pair.Member = M;
				Pair.Slot = S;
				Pairs.Add(Pair);
			}
		}
		Pairs.Sort([](const FAssignPair& A, const FAssignPair& B)
		{
			if (A.DistSq != B.DistSq) { return A.DistSq < B.DistSq; }
			return A.Member != B.Member ? A.Member < B.Member : A.Slot < B.Slot;
		});
		TArray<int32> MemberSlot;
		MemberSlot.Init(-1, MemberCount);
		TArray<bool> SlotTaken;
		SlotTaken.Init(false, MemberCount);
		int32 Assigned = 0;
		for (const FAssignPair& Pair : Pairs)
		{
			if (MemberSlot[Pair.Member] == -1 && !SlotTaken[Pair.Slot])
			{
				MemberSlot[Pair.Member] = Pair.Slot;
				SlotTaken[Pair.Slot] = true;
				if (++Assigned == MemberCount) { break; }
			}
		}
		if (Assigned != MemberCount)
		{
			return false;
		}
		TArray<int32> CheckOrder;
		CheckOrder.Reserve(MemberCount);
		for (int32 M = 0; M < MemberCount; ++M) { CheckOrder.Add(M); }
		CheckOrder.Sort([&](int32 A, int32 B)
		{
			const double DA = FVector::DistSquared2D(MemberLocations[A], SlotGrounds[MemberSlot[A]]);
			const double DB = FVector::DistSquared2D(MemberLocations[B], SlotGrounds[MemberSlot[B]]);
			return DA == DB ? A < B : DA > DB;
		});
		const int32 ToCheck = FMath::Min(MemberCount, RTSP9Tactics::MaxMembersPathChecked);
		for (int32 Index = 0; Index < ToCheck; ++Index)
		{
			if (Budget <= 0)
			{
				return false;
			}
			const int32 M = CheckOrder[Index];
			TArray<FVector> MemberPath;
			--Budget;
			++OutPathChecks;
			if (!FRTSFormationPlanner::FindPath(*World, MemberLocations[M], SlotGrounds[MemberSlot[M]], MemberPath) || MemberPath.IsEmpty())
			{
				return false;
			}
		}
		return true;
	};
	auto TryCandidate = [&](const FVector& BaseCandidate, FVector& OutGround, bool& bOutWaypoint) -> bool
	{
		if (FMath::Abs(BaseCandidate.X) > 8600.0 || FMath::Abs(BaseCandidate.Y) > 7100.0)
		{
			return false;
		}
		FVector Ground = FVector::ZeroVector;
		if (!FRTSFormationPlanner::ProjectGround(*World, FVector(BaseCandidate.X, BaseCandidate.Y, Centroid.Z + 20.0), 200.0, Ground)
			|| !FRTSFormationPlanner::IsClear(*World, Ground) || IsExcludedPoint(Ground))
		{
			return false;
		}
		TArray<FVector> CentroidPath;
		if (ValidateFormationAt(Ground, &CentroidPath))
		{
			OutGround = Ground;
			bOutWaypoint = false;
			return true;
		}
		if (CentroidPath.IsEmpty() || Budget < NeededPerCandidate)
		{
			return false;
		}
		// Dynamic intermediate point along the actually reachable centroid route (never past the failed goal).
		TArray<FVector> RoutePoints;
		RoutePoints.Reserve(CentroidPath.Num() + 1);
		RoutePoints.Add(Centroid);
		for (const FVector& Point : CentroidPath) { RoutePoints.Add(Point); }
		double TotalLength = 0.0;
		for (int32 Index = 1; Index < RoutePoints.Num(); ++Index)
		{
			TotalLength += FVector::Dist2D(RoutePoints[Index - 1], RoutePoints[Index]);
		}
		if (TotalLength < 400.0)
		{
			return false;
		}
		const double TargetDistance = FMath::Clamp(TotalLength * 0.6, 250.0, FMath::Max(250.0, TotalLength - 300.0));
		double Accumulated = 0.0;
		FVector Intermediate = Centroid;
		for (int32 Index = 1; Index < RoutePoints.Num(); ++Index)
		{
			const FVector& Prev = RoutePoints[Index - 1];
			const FVector& Cur = RoutePoints[Index];
			const double Segment = FVector::Dist2D(Prev, Cur);
			if (Segment <= 1.0e-3) { continue; }
			if (Accumulated + Segment >= TargetDistance)
			{
				Intermediate = FMath::Lerp(Prev, Cur, (TargetDistance - Accumulated) / Segment);
				break;
			}
			Accumulated += Segment;
			Intermediate = Cur;
		}
		if (FVector::Dist2D(Intermediate, Centroid) < 200.0)
		{
			return false;
		}
		FVector IntermediateGround = FVector::ZeroVector;
		if (!FRTSFormationPlanner::ProjectGround(*World, FVector(Intermediate.X, Intermediate.Y, Centroid.Z + 60.0), 160.0, IntermediateGround)
			|| !FRTSFormationPlanner::IsClear(*World, IntermediateGround) || IsExcludedPoint(IntermediateGround))
		{
			return false;
		}
		if (ValidateFormationAt(IntermediateGround, nullptr))
		{
			OutGround = IntermediateGround;
			bOutWaypoint = true;
			return true;
		}
		return false;
	};
	constexpr int32 MaxRings = 5;
	for (int32 CandidateIndex = 0; CandidateIndex <= MaxRings * 8; ++CandidateIndex)
	{
		if (Budget < NeededPerCandidate)
		{
			break;
		}
		FVector Candidate = Desired;
		if (CandidateIndex > 0)
		{
			const int32 Ring = 1 + (CandidateIndex - 1) / 8;
			const double Angle = ((CandidateIndex - 1) % 8) * UE_PI / 4.0;
			Candidate = Desired + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (Ring * 280.0);
		}
		FVector Ground = FVector::ZeroVector;
		bool bWaypoint = false;
		if (TryCandidate(Candidate, Ground, bWaypoint))
		{
			OutDestination = Ground;
			bOutIntermediate = bWaypoint;
			return true;
		}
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
		if (P9.bRequestActive || P9.bAccepted) { ++P9.G2RetreatReleases; P9Release(TEXT("g2_gone"), true); }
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
		if (P9.bRequestActive || P9.bAccepted) { ++P9.G2RetreatReleases; P9Release(TEXT("g2_retreat"), true); }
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

	// P9: G2 publishes a jointly supportable visible target to G7 at the same AI decision cadence.
	UpdateP9G2Publish(Now, AI, Centroid, bAllowAcquire);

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

int32 URTSCombatSimulation::CountAliveArmoredVehiclesInGroup(FName GroupKey) const
{
	int32 Count = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.bAlive && Unit.GroupKey == GroupKey && Unit.Faction == ERTSCombatFaction::Enemy && IsArmoredVehicleUnit(Unit))
		{
			++Count;
		}
	}
	return Count;
}

void URTSCombatSimulation::UpdateP9SquadDispatch(float Dt, bool bAllowAcquire)
{
	UWorld* World = GetWorld();
	URTSSquadMovementSubsystem* Movement = World ? World->GetSubsystem<URTSSquadMovementSubsystem>() : nullptr;
	if (!World || !Movement || !bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing || IsCampaignBriefingFrozen() || World->IsPaused())
	{
		return;
	}
	// Briefing/buffer freeze: no evaluation and no orders until weapons are live; terminal handled above.
	if (bBufferActive || !bAllowAcquire)
	{
		return;
	}
	const float RawDecisionInterval = CVarRTSAIDecisionInterval.GetValueOnGameThread();
	if (!RTSAI::StepDecisionClock(P9TacticsDecisionAccumulator, Dt, RawDecisionInterval))
	{
		return;
	}
	const float Now = ElapsedSeconds;
	int32 PathCheckBudgetRemaining = RTSP9Tactics::PathCheckBudgetPerDecisionTick;
	auto RecordDestinationFailure = [&](FP9SquadDispatchState& State, FName GroupKey, const FVector& FailedDestination, const TCHAR* Reason)
	{
		RTSP9Tactics::AddFailureRecord(State.DestinationFailures, FailedDestination, Now);
		++State.ConsecutiveFailures;
		const RTSP9Tactics::FFailureDecision Response = RTSP9Tactics::PlanFailureResponse(State.ConsecutiveFailures);
		State.bRouteInvalid = Response.bRouteInvalid;
		State.bClaimActive = false;
		State.ClaimedDestination = FVector::ZeroVector;
		State.bArrivedAtMission = false;
		State.bTrackedIntermediate = false;
		if (Response.bStandby)
		{
			State.ForcedStandbyUntil = Now + RTSP9Tactics::StandbyAfterFailuresSeconds;
			State.NextActionTime = FMath::Max(State.NextActionTime, State.ForcedStandbyUntil);
			State.Role = static_cast<uint8>(RTSP9Tactics::ERole::Standby);
			State.bHasDecision = false;
			State.bNeedsReevaluation = false;
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f standby squad=%s reason=%s fails=%d release_claim=1 retry=%.1f dest=(%.0f,%.0f)"),
				Now, *GroupKey.ToString(), Reason, State.ConsecutiveFailures, Response.BackoffSeconds, FailedDestination.X, FailedDestination.Y);
		}
		else
		{
			State.NextActionTime = FMath::Max(State.NextActionTime, Now + Response.BackoffSeconds);
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f failure squad=%s reason=%s fails=%d release_claim=1 retry=%.1f dest=(%.0f,%.0f)"),
				Now, *GroupKey.ToString(), Reason, State.ConsecutiveFailures, Response.BackoffSeconds, FailedDestination.X, FailedDestination.Y);
		}
	};

	// Dynamic discovery from registered enemy infantry only; exclude dedicated G2 AI, vehicles and friendly/player groups.
	struct FGroupAggregate
	{
		FName GroupKey = NAME_None;
		FVector CentroidSum = FVector::ZeroVector;
		int32 InfantryAlive = 0;
		int32 VehiclesAlive = 0;
	};
	TMap<FName, FGroupAggregate> Aggregates;
	for (const FUnit& Unit : Units)
	{
		if (!Unit.bAlive || Unit.Faction != ERTSCombatFaction::Enemy || Unit.GroupKey.IsNone())
		{
			continue;
		}
		const FVector Location = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
		FGroupAggregate& Aggregate = Aggregates.FindOrAdd(Unit.GroupKey);
		Aggregate.GroupKey = Unit.GroupKey;
		if (IsArmoredVehicleUnit(Unit))
		{
			++Aggregate.VehiclesAlive;
		}
		else
		{
			Aggregate.CentroidSum += Location;
			++Aggregate.InfantryAlive;
		}
	}
	TArray<FName> EligibleKeys;
	for (const TPair<FName, FGroupAggregate>& Pair : Aggregates)
	{
		const FGroupAggregate& Aggregate = Pair.Value;
		if (Aggregate.GroupKey.IsNone() || Aggregate.InfantryAlive <= 0 || Aggregate.VehiclesAlive > 0)
		{
			continue;
		}
		if (Aggregate.GroupKey == EnemyAIGroupId || EnemyAIStates.Contains(Aggregate.GroupKey))
		{
			continue;
		}
		EligibleKeys.Add(Aggregate.GroupKey);
	}
	for (auto It = P9TacticsSquads.CreateIterator(); It; ++It)
	{
		if (EligibleKeys.Contains(It.Key()))
		{
			continue;
		}
		FP9SquadDispatchState& State = It.Value();
		if (!State.bLostLogged && State.InitialAlive > 0)
		{
			State.bLostLogged = true;
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f squad_lost squad=%s role=%s accepts=%d fails=%d"),
				Now, *It.Key().ToString(), RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(State.Role)), State.AcceptCount, State.FailCount);
		}
		It.RemoveCurrent();
	}
	if (EligibleKeys.Num() == 0)
	{
		return; // no eligible squads: quiet degradation, no orders and no errors
	}
	EligibleKeys.Sort([](const FName& A, const FName& B) { return A.ToString() < B.ToString(); });

	const float MemorySeconds = FogState.IsActive() ? FogState.GetConfig().MemorySeconds : RTSP9Tactics::MemorySecondsDefault;
	TArray<FRTSFogVisibleUnit> VisibleEnemies;
	TArray<FRTSFogMemoryEntry> MemoryEntries;
	GetFogVisibleEnemies(ERTSCombatFaction::Enemy, VisibleEnemies);
	GetFogMemoryList(ERTSCombatFaction::Enemy, MemoryEntries);
	RTSP9Tactics::FContext Context;
	Context.ObjectiveCenter = CaptureConfig.Center;
	Context.ObjectiveRadius = CaptureConfig.Radius;
	Context.bHasObjective = FMath::IsFinite(CaptureConfig.Radius) && CaptureConfig.Radius > 0.0f && !CaptureConfig.Center.ContainsNaN();
	Context.MemorySeconds = MemorySeconds;
	RTSP9Tactics::BuildKnownContacts(VisibleEnemies, MemoryEntries, MemorySeconds, Context.Contacts);

	TArray<RTSP9Tactics::FSquadSituation> Situations;
	Situations.Reserve(EligibleKeys.Num());
	TMap<FName, FVector> Centroids;
	for (const FName GroupKey : EligibleKeys)
	{
		const FGroupAggregate& Aggregate = Aggregates.FindChecked(GroupKey);
		const FVector Centroid = Aggregate.CentroidSum / static_cast<float>(Aggregate.InfantryAlive);
		FP9SquadDispatchState& State = P9TacticsSquads.FindOrAdd(GroupKey);
		if (State.GroupKey.IsNone())
		{
			State.GroupKey = GroupKey;
			State.InitialAlive = Aggregate.InfantryAlive;
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f discover squad=%s alive=%d role=undecided"), Now, *GroupKey.ToString(), Aggregate.InfantryAlive);
		}
		if (State.InitialAlive <= 0) { State.InitialAlive = Aggregate.InfantryAlive; }
		if (Aggregate.InfantryAlive > State.InitialAlive) { State.InitialAlive = Aggregate.InfantryAlive; }
		// Sparse player-vision evidence for logs only; never used by decision logic.
		if (FogState.IsActive())
		{
			for (int32 Index = 0; Index < Units.Num(); ++Index)
			{
				const FUnit& Unit = Units[Index];
				if (!Unit.bAlive || Unit.GroupKey != GroupKey || State.SeenByPlayerUnits.Contains(Unit.UnitKey))
				{
					continue;
				}
				if (ComputeUnitVisibleTo(ERTSCombatFaction::Friendly, Index))
				{
					State.SeenByPlayerUnits.Add(Unit.UnitKey);
					UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f vision squad=%s unit=%s entered_player_view=1 seen=%d/%d"),
						Now, *GroupKey.ToString(), *Unit.UnitKey.ToString(), State.SeenByPlayerUnits.Num(), Aggregate.InfantryAlive);
				}
			}
		}
		const FSquadState* Squad = FindSquad(GroupKey);
		RTSP9Tactics::FSquadSituation Situation;
		Situation.GroupKey = GroupKey;
		Situation.Centroid = Centroid;
		Situation.Alive = Aggregate.InfantryAlive;
		Situation.InitialAlive = State.InitialAlive;
		Situation.Suppression = Squad ? Squad->Suppression : 0.0f;
		Situation.Morale = Squad ? Squad->Morale : 100.0f;
		Situations.Add(Situation);
		Centroids.Add(GroupKey, Centroid);
	}

	TMap<FName, bool> RetreatingNow;
	for (TPair<FName, FP9SquadDispatchState>& Pair : P9TacticsSquads)
	{
		FP9SquadDispatchState& State = Pair.Value;
		const FSquadState* StateSquad = FindSquad(Pair.Key);
		const bool bRetreatNow = StateSquad && (StateSquad->bRetreating || Movement->IsRetreating(Pair.Key));
		RetreatingNow.Add(Pair.Key, bRetreatNow);
		if (bRetreatNow)
		{
			// Retreating squads drop their old occupancy claim immediately; recovery re-evaluates from scratch.
			State.bClaimActive = false;
			State.bNeedsReevaluation = true;
		}
		else if (State.bNeedsReevaluation)
		{
			State.bNeedsReevaluation = false;
			State.bHasDecision = false;
			State.bClaimActive = false;
			State.ConsecutiveFailures = 0;
			State.bRouteInvalid = false;
		}
	}
	TArray<RTSP9Tactics::FClaim> SeedClaims;
	for (const TPair<FName, FP9SquadDispatchState>& Pair : P9TacticsSquads)
	{
		const FP9SquadDispatchState& State = Pair.Value;
		const FName Key = Pair.Key;
		if (!State.bHasDecision || !State.bClaimActive || State.ForcedStandbyUntil > Now
			|| static_cast<RTSP9Tactics::ERole>(State.Role) == RTSP9Tactics::ERole::Standby
			|| RetreatingNow.FindRef(Key))
		{
			continue;
		}
		RTSP9Tactics::FClaim Claim;
		Claim.GroupKey = Key;
		Claim.Role = static_cast<RTSP9Tactics::ERole>(State.Role);
		Claim.Destination = State.ClaimedDestination.IsNearlyZero() ? State.DesiredDestination : State.ClaimedDestination;
		Claim.Centroid = Centroids.FindRef(Key);
		if (Claim.Destination.ContainsNaN() || Claim.Destination.IsNearlyZero())
		{
			continue;
		}
		SeedClaims.Add(Claim);
	}
	TArray<RTSP9Tactics::FDecision> Decisions;
	TArray<TArray<RTSP9Tactics::FCandidate>> CandidateLists;
	RTSP9Tactics::PlanAssignments(Situations, Context, SeedClaims, Decisions, &CandidateLists);

	for (int32 SituationIndex = 0; SituationIndex < Situations.Num(); ++SituationIndex)
	{
		const RTSP9Tactics::FSquadSituation& Situation = Situations[SituationIndex];
		const RTSP9Tactics::FDecision& Decision = Decisions[SituationIndex];
		const TArray<RTSP9Tactics::FCandidate>& Candidates = CandidateLists[SituationIndex];
		const FName GroupKey = Situation.GroupKey;
		FP9SquadDispatchState& State = P9TacticsSquads.FindChecked(GroupKey);
		const FSquadState* Squad = FindSquad(GroupKey);
		if (!Squad)
		{
			continue;
		}
		const bool bRetreating = Squad->bRetreating || Movement->IsRetreating(GroupKey);
		if (bRetreating)
		{
			// Never interrupt or compete with an accepted retreat.
			if (State.TrackedOrderSequence != 0)
			{
				State.TrackedOrderSequence = 0;
				State.TrackedRole = 0;
				State.NextActionTime = FMath::Max(State.NextActionTime, Now + 1.5f);
			}
			if (State.bHasDecision)
			{
				State.ClaimedDestination = State.DesiredDestination;
			}
			if (!State.bRetreatLogged)
			{
				State.bRetreatLogged = true;
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f hold squad=%s reason=retreating role=%s alive=%d"),
					Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(State.Role)), Situation.Alive);
			}
			continue;
		}
		if (State.bRetreatLogged)
		{
			State.bRetreatLogged = false;
			State.NextActionTime = FMath::Max(State.NextActionTime, Now + 0.75f);
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f resume squad=%s reason=retreat_recovered role=%s"),
				Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(State.Role)));
		}
		if (State.ForcedStandbyUntil > 0.0f)
		{
			if (Now < State.ForcedStandbyUntil)
			{
				State.ClaimedDestination = Situation.Centroid;
				continue;
			}
			State.ForcedStandbyUntil = 0.0f;
			State.ConsecutiveFailures = 0;
			State.bRouteInvalid = false;
			State.bNeedsReevaluation = false;
			State.bClaimActive = false;
			State.bHasDecision = false;
			State.NextActionTime = FMath::Max(State.NextActionTime, Now + 0.25f);
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f standby_expire squad=%s reason=reevaluate"), Now, *GroupKey.ToString());
		}
		RTSP9Tactics::PruneFailureRecords(State.DestinationFailures, Now);

		float CurrentRoleScoreNow = 0.0f;
		if (State.bHasDecision)
		{
			if (const RTSP9Tactics::FCandidate* CurrentCandidate = RTSP9Tactics::FindMatchingCandidate(Candidates, static_cast<RTSP9Tactics::ERole>(State.Role), State.DesiredDestination))
			{
				CurrentRoleScoreNow = CurrentCandidate->Score;
			}
		}
		RTSP9Tactics::FCandidate Recommended;
		Recommended.Role = Decision.Role;
		Recommended.Score = Decision.Score;
		Recommended.Desired = Decision.Desired;
		Recommended.Side = Decision.Side;
		Recommended.Reason = Decision.Reason;
		RTSP9Tactics::FDebounceMemory DebounceMemory;
		DebounceMemory.bHasDecision = State.bHasDecision;
		DebounceMemory.Role = static_cast<RTSP9Tactics::ERole>(State.Role);
		DebounceMemory.Desired = State.DesiredDestination;
		DebounceMemory.CurrentScore = State.CurrentScore;
		DebounceMemory.LastChangeTime = State.LastRoleChangeTime;
		DebounceMemory.bCurrentRouteInvalid = State.bRouteInvalid;
		const RTSP9Tactics::FDebounceParams DebounceParams;
		RTSP9Tactics::ERole ChosenRole = RTSP9Tactics::ERole::Standby;
		FVector ChosenDesired = FVector::ZeroVector;
		float ChosenScore = 0.0f;
		const RTSP9Tactics::ESwitchResult SwitchResult = RTSP9Tactics::ApplyDecisionDebounce(DebounceMemory, Recommended,
			CurrentRoleScoreNow, Now, DebounceParams, ChosenRole, ChosenDesired, ChosenScore);
		const bool bMissionChanged = SwitchResult == RTSP9Tactics::ESwitchResult::Initial || SwitchResult == RTSP9Tactics::ESwitchResult::Switch;
		if (bMissionChanged)
		{
			const bool bHadDecision = State.bHasDecision;
			const uint8 OldRole = State.Role;
			State.bHasDecision = true;
			State.Role = static_cast<uint8>(ChosenRole);
			State.FlankSide = Decision.Side;
			State.DecisionReason = Decision.Reason;
			State.DesiredDestination = ChosenDesired;
			State.ClaimedDestination = ChosenDesired;
			State.CurrentScore = ChosenScore;
			State.LastDecisionTime = Now;
			State.LastRoleChangeTime = Now;
			State.bArrivedAtMission = false;
			State.bRouteInvalid = false;
			State.bClaimActive = true;
			State.bTrackedIntermediate = false;
			if (bHadDecision) { ++State.ReassignCount; }
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f %s squad=%s role=%s side=%d score=%.1f prevRole=%s reassign=%d dest=(%.0f,%.0f) contacts=%d reason=%s candidates=[%s]"),
				Now, SwitchResult == RTSP9Tactics::ESwitchResult::Initial ? TEXT("decide") : TEXT("reassign"), *GroupKey.ToString(),
				RTSP9Tactics::RoleName(ChosenRole), Decision.Side, ChosenScore,
				bHadDecision ? RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(OldRole)) : TEXT("none"), State.ReassignCount,
				ChosenDesired.X, ChosenDesired.Y, Context.Contacts.Num(), *Decision.Reason.ToString(), *RTSP9Tactics::CandidateScoresText(Candidates));
		}
		else
		{
			State.CurrentScore = ChosenScore;
		}

		FRTSSquadOrder ActiveOrder;
		const bool bHasActive = Movement->GetActiveOrder(GroupKey, ActiveOrder);
		const bool bOwnOrderActive = bHasActive && State.TrackedOrderSequence != 0 && ActiveOrder.Sequence == State.TrackedOrderSequence;
		if (State.TrackedOrderSequence != 0 && !bOwnOrderActive)
		{
			// Tracked order left the active slot: read the real movement result instead of assuming success.
			ERTSSquadOrderResult Result = ERTSSquadOrderResult::Stopped;
			bool bFoundResult = false;
			const TArray<FRTSSquadFeedback>& Feedback = Movement->GetRecentFeedback();
			for (int32 Index = Feedback.Num() - 1; Index >= 0; --Index)
			{
				const FRTSSquadFeedback& Entry = Feedback[Index];
				if (Entry.Group == GroupKey && Entry.Sequence == State.TrackedOrderSequence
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
			const uint64 FinishedSeq = State.TrackedOrderSequence;
			const uint8 FinishedRole = State.TrackedRole;
			const FVector FinishedDesired = State.TrackedDesired;
			const bool bFinishedIntermediate = State.bTrackedIntermediate;
			State.TrackedOrderSequence = 0;
			State.TrackedRole = 0;
			State.bTrackedIntermediate = false;
			const FVector TrackedDestination = State.TrackedDestination;
			const float DistToDestination = static_cast<float>(FVector::Dist2D(Situation.Centroid, TrackedDestination));
			const bool bFinishedMatchesMission = !bFinishedIntermediate && FinishedRole == State.Role
				&& FVector::Dist2D(FinishedDesired, State.DesiredDestination) <= RTSP9Tactics::DestinationToleranceCm;
			const bool bRealArrival = RTSP9Tactics::IsMissionArrival(Result == ERTSSquadOrderResult::Arrived,
				Situation.Centroid, TrackedDestination, RTSP9Tactics::ArrivalRadiusCm, bFinishedIntermediate);
			const bool bPositionAtDestination = Result == ERTSSquadOrderResult::Arrived
				&& RTSP9Tactics::IsPositionArrived(Situation.Centroid, TrackedDestination, RTSP9Tactics::ArrivalRadiusCm);
			if (bPositionAtDestination && bFinishedIntermediate)
			{
				// Reached an intermediate waypoint: not the mission destination; continue the next leg.
				State.bArrivedAtMission = false;
				State.NextActionTime = FMath::Max(State.NextActionTime, Now + 0.5f);
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f waypoint squad=%s role=%s seq=%llu centroid=(%.0f,%.0f) dest=(%.0f,%.0f) dist=%.0f arrival=0"),
					Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(State.Role)), static_cast<unsigned long long>(FinishedSeq),
					Situation.Centroid.X, Situation.Centroid.Y, TrackedDestination.X, TrackedDestination.Y, DistToDestination);
				continue;
			}
			if (bRealArrival)
			{
				State.bArrivedAtMission = bFinishedMatchesMission;
				State.ClaimedDestination = TrackedDestination;
				State.bClaimActive = true;
				State.bRouteInvalid = false;
				State.ConsecutiveFailures = 0;
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f arrive squad=%s role=%s seq=%llu centroid=(%.0f,%.0f) dest=(%.0f,%.0f) dist=%.0f posOk=1 alive=%d"),
					Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(State.Role)), static_cast<unsigned long long>(FinishedSeq),
					Situation.Centroid.X, Situation.Centroid.Y, TrackedDestination.X, TrackedDestination.Y, DistToDestination, Situation.Alive);
				if (bFinishedMatchesMission)
				{
					State.NextActionTime = FMath::Max(State.NextActionTime, Now + 0.75f);
					continue;
				}
			}
			else
			{
				++State.FailCount;
				State.bArrivedAtMission = false;
				RecordDestinationFailure(State, GroupKey, TrackedDestination, bFinishedIntermediate ? TEXT("waypoint_failed") : TEXT("order_end"));
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f order_end squad=%s role=%s seq=%llu result=%s posOk=0 dist=%.0f fails=%d retry=%.1f"),
					Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(static_cast<RTSP9Tactics::ERole>(State.Role)), static_cast<unsigned long long>(FinishedSeq),
					SquadOrderResultName(Result), DistToDestination, State.FailCount, FMath::Max(0.0f, State.NextActionTime - Now));
				continue;
			}
		}

		const RTSP9Tactics::ERole CurrentRole = static_cast<RTSP9Tactics::ERole>(State.Role);
		if (CurrentRole == RTSP9Tactics::ERole::Standby)
		{
			if (bOwnOrderActive)
			{
				FRTSSquadOrder StopOrder;
				StopOrder.Type = ERTSSquadOrderType::Stop;
				StopOrder.Source = ERTSSquadOrderSource::AI;
				StopOrder.bInterruptible = true;
				StopOrder.bQueue = false;
				const FRTSSquadFeedback Fb = Movement->SubmitOrder(GroupKey, StopOrder);
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f stop squad=%s role=standby seq=%llu result=%s reason=standby"),
					Now, *GroupKey.ToString(), static_cast<unsigned long long>(State.TrackedOrderSequence), SquadOrderResultName(Fb.Result));
				State.TrackedOrderSequence = 0;
				State.TrackedRole = 0;
				State.NextActionTime = Now + 0.75f;
			}
			else if (bHasActive && State.LastForeignOrderSequence != ActiveOrder.Sequence)
			{
				State.LastForeignOrderSequence = ActiveOrder.Sequence;
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f hold squad=%s reason=other_order seq=%llu type=%d"),
					Now, *GroupKey.ToString(), static_cast<unsigned long long>(ActiveOrder.Sequence), int32(ActiveOrder.Type));
			}
			State.ClaimedDestination = Situation.Centroid;
			State.bClaimActive = false;
			State.bTrackedIntermediate = false;
			continue;
		}

		if (bHasActive && !bOwnOrderActive)
		{
			// Another controller owns an active order: never interrupt it.
			if (State.LastForeignOrderSequence != ActiveOrder.Sequence)
			{
				State.LastForeignOrderSequence = ActiveOrder.Sequence;
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f hold squad=%s reason=other_order seq=%llu type=%d"),
					Now, *GroupKey.ToString(), static_cast<unsigned long long>(ActiveOrder.Sequence), int32(ActiveOrder.Type));
			}
			continue;
		}
		const bool bActiveMatchesMission = bOwnOrderActive && State.TrackedRole == State.Role
			&& FVector::Dist2D(State.TrackedDesired, State.DesiredDestination) <= RTSP9Tactics::DestinationToleranceCm;
		if (bActiveMatchesMission)
		{
			if (Now >= State.NextProgressLogTime
				|| FVector::Dist2D(Situation.Centroid, State.LastProgressCentroid) >= RTSP9Tactics::ProgressLogDistanceCm)
			{
				State.NextProgressLogTime = Now + RTSP9Tactics::ProgressLogIntervalSeconds;
				State.LastProgressCentroid = Situation.Centroid;
				UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f progress squad=%s role=%s seq=%llu centroid=(%.0f,%.0f) dist=%.0f alive=%d"),
					Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(CurrentRole), static_cast<unsigned long long>(State.TrackedOrderSequence),
					Situation.Centroid.X, Situation.Centroid.Y, FVector::Dist2D(Situation.Centroid, State.TrackedDestination), Situation.Alive);
			}
			continue;
		}
		if (!bHasActive && State.bArrivedAtMission && !bMissionChanged)
		{
			continue;
		}
		if (Now < State.NextActionTime)
		{
			continue;
		}
		const FVector Desired = State.DesiredDestination;
		TArray<FVector> AvoidLocations;
		for (const TPair<FName, FP9SquadDispatchState>& Pair : P9TacticsSquads)
		{
			if (Pair.Key == GroupKey || !Pair.Value.bHasDecision || !Pair.Value.bClaimActive
				|| Pair.Value.ForcedStandbyUntil > Now || RetreatingNow.FindRef(Pair.Key))
			{
				continue;
			}
			if (!Pair.Value.ClaimedDestination.IsNearlyZero())
			{
				AvoidLocations.Add(Pair.Value.ClaimedDestination);
			}
		}
		for (const RTSP9Tactics::FSquadSituation& Other : Situations)
		{
			if (Other.GroupKey != GroupKey)
			{
				AvoidLocations.Add(Other.Centroid);
			}
		}
		if (PathCheckBudgetRemaining <= 0)
		{
			State.NextActionTime = FMath::Max(State.NextActionTime, Now + 0.35f);
			continue;
		}
		FVector Destination = FVector::ZeroVector;
		bool bIntermediateDestination = false;
		int32 PathChecksUsed = 0;
		const int32 SquadBudget = FMath::Min(PathCheckBudgetRemaining, RTSP9Tactics::PathCheckBudgetPerSquad);
		const bool bFoundDestination = FindP9MoveDestination(GroupKey, Desired, Situation.Centroid, Situation.Alive,
			AvoidLocations, 600.0f, State.DestinationFailures, RTSP9Tactics::FailureExclusionRadiusCm,
			SquadBudget, Destination, bIntermediateDestination, PathChecksUsed);
		PathCheckBudgetRemaining = FMath::Max(0, PathCheckBudgetRemaining - PathChecksUsed);
		if (!bFoundDestination)
		{
			RecordDestinationFailure(State, GroupKey, Desired, TEXT("no_destination"));
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f no_destination squad=%s role=%s desired=(%.0f,%.0f) reason=%s checks=%d fails=%d retry=%.1f"),
				Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(CurrentRole), Desired.X, Desired.Y, *State.DecisionReason.ToString(),
				PathChecksUsed, State.ConsecutiveFailures, FMath::Max(0.0f, State.NextActionTime - Now));
			continue;
		}
		FRTSSquadOrder Order;
		// AttackMove reuses original movement/facing/combat and pauses for engagements instead of breaking them.
		Order.Type = ERTSSquadOrderType::AttackMove;
		Order.Source = ERTSSquadOrderSource::AI;
		Order.Destination = Destination;
		Order.Formation = ERTSFormation::Loose;
		Order.Speed = 520.0f;
		Order.TimeoutSeconds = 12.0f;
		Order.bInterruptible = true;
		Order.bQueue = false;
		const FRTSSquadFeedback Fb = Movement->SubmitOrder(GroupKey, Order);
		if (Fb.Result == ERTSSquadOrderResult::Accepted)
		{
			State.TrackedOrderSequence = Fb.Sequence;
			State.TrackedRole = State.Role;
			State.TrackedDestination = Destination;
			State.TrackedDesired = Desired;
			State.bTrackedIntermediate = bIntermediateDestination;
			State.ClaimedDestination = Destination;
			State.bClaimActive = true;
			State.bRouteInvalid = false;
			State.LastProgressCentroid = Situation.Centroid;
			State.NextProgressLogTime = Now + RTSP9Tactics::ProgressLogIntervalSeconds;
			State.NextActionTime = Now + 1.2f;
			State.LastRejectResult = 255;
			State.bArrivedAtMission = false;
			++State.AcceptCount;
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f accept squad=%s role=%s side=%d seq=%llu dest=(%.0f,%.0f) desired=(%.0f,%.0f) dist=%.0f waypoint=%d checks=%d reason=%s arrival=0"),
				Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(CurrentRole), State.FlankSide, static_cast<unsigned long long>(Fb.Sequence),
				Destination.X, Destination.Y, Desired.X, Desired.Y, FVector::Dist2D(Situation.Centroid, Destination),
				bIntermediateDestination ? 1 : 0, PathChecksUsed, *State.DecisionReason.ToString());
			continue;
		}
		const uint8 ResultByte = static_cast<uint8>(Fb.Result);
		if (State.LastRejectResult != ResultByte)
		{
			State.LastRejectResult = ResultByte;
			UE_LOG(LogTemp, Warning, TEXT("[P9Tactics] t=%.2f reject squad=%s role=%s result=%s dest=(%.0f,%.0f) reason=%s"),
				Now, *GroupKey.ToString(), RTSP9Tactics::RoleName(CurrentRole), SquadOrderResultName(Fb.Result), Destination.X, Destination.Y, *State.DecisionReason.ToString());
		}
		const bool bHardReject = Fb.Result == ERTSSquadOrderResult::NoPath || Fb.Result == ERTSSquadOrderResult::NoSpace
			|| Fb.Result == ERTSSquadOrderResult::InvalidTarget || Fb.Result == ERTSSquadOrderResult::InvalidParameters
			|| Fb.Result == ERTSSquadOrderResult::UnknownGroup || Fb.Result == ERTSSquadOrderResult::NoMembers
			|| Fb.Result == ERTSSquadOrderResult::Unsupported;
		if (bHardReject)
		{
			RecordDestinationFailure(State, GroupKey, Destination, TEXT("reject"));
		}
		else
		{
			State.NextActionTime = Now + 1.25f;
		}
	}
}

bool URTSCombatSimulation::IsP9CoordEnabled() const
{
	return CVarRTSP9Coord.GetValueOnGameThread() != 0;
}

void URTSCombatSimulation::ResetP9State()
{
	P9 = FP9CoordState();
	P9TacticsSquads.Reset();
	P9TacticsDecisionAccumulator = 0.0f;
}

void URTSCombatSimulation::P9ClearAppliedSelection()
{
	for (FUnit& Unit : Units)
	{
		if (!Unit.bP9SelectedTarget)
		{
			continue;
		}
		if (Units.IsValidIndex(Unit.TargetIndex) && !P9.AppliedTargetKey.IsNone()
			&& Units[Unit.TargetIndex].UnitKey == P9.AppliedTargetKey)
		{
			// Fall back to original AI fire control: drop only the stale P9-coordinated target.
			Unit.TargetIndex = INDEX_NONE;
		}
		Unit.bP9SelectedTarget = false;
	}
	P9.AppliedShooterIndex = INDEX_NONE;
	P9.AppliedTargetKey = NAME_None;
}

void URTSCombatSimulation::P9Release(FName Reason, bool bLog)
{
	if (!P9.bRequestActive && !P9.bAccepted && P9.RequestedTargetKey.IsNone() && P9.AcceptedTargetKey.IsNone()
		&& P9.AppliedShooterIndex == INDEX_NONE && P9.AppliedTargetKey.IsNone())
	{
		return;
	}
	const FName OldRequested = P9.RequestedTargetKey;
	const FName OldAccepted = P9.AcceptedTargetKey;
	const bool bHadRequest = P9.bRequestActive;
	const bool bHadAccepted = P9.bAccepted;
	P9ClearAppliedSelection();
	P9.bRequestActive = false;
	P9.bAccepted = false;
	P9.RequestedTargetKey = NAME_None;
	P9.AcceptedTargetKey = NAME_None;
	P9.AcceptedSinceTime = -1.0f;
	P9.LastReleaseReason = Reason;
	P9.LastReleaseTime = ElapsedSeconds;
	++P9.ReleaseCount;
	if (bLog)
	{
		UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f release target=%s accepted=%s reason=%s hadRequest=%d hadAccept=%d"),
			ElapsedSeconds, *OldRequested.ToString(), *OldAccepted.ToString(), *Reason.ToString(), bHadRequest ? 1 : 0, bHadAccepted ? 1 : 0);
	}
}

bool URTSCombatSimulation::IsP9TargetVisibleToActiveG2(int32 TargetIdx) const
{
	if (!Units.IsValidIndex(TargetIdx))
	{
		return false;
	}
	const FUnit& Target = Units[TargetIdx];
	if (!Target.bAlive || Target.Faction == ERTSCombatFaction::Enemy)
	{
		return false;
	}
	if (IsSquadRetreating(EnemyAIGroupId) || CountAliveInfantryInGroup(EnemyAIGroupId) <= 0)
	{
		return false;
	}
	// Faction visibility gate precedes any coordinate/LOS read of the target.
	if (FogState.IsActive() && !ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, TargetIdx))
	{
		return false;
	}
	const FVector TargetLoc = Target.Actor.IsValid() ? Target.Actor->GetActorLocation() : Target.LastLocation;
	const float LocalSightRange = FogState.IsActive() ? FogState.GetConfig().VisionRange : CombatRange;
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Soldier = Units[Index];
		if (!Soldier.bAlive || Soldier.GroupKey != EnemyAIGroupId || Soldier.Faction != ERTSCombatFaction::Enemy
			|| IsArmoredVehicleUnit(Soldier))
		{
			continue;
		}
		const FVector SoldierLoc = Soldier.Actor.IsValid() ? Soldier.Actor->GetActorLocation() : Soldier.LastLocation;
		if (FVector::Dist(SoldierLoc, TargetLoc) <= LocalSightRange && HasLineOfSightBetween(Index, TargetIdx))
		{
			return true;
		}
	}
	return false;
}

bool URTSCombatSimulation::EvaluateP9TargetForG7(FName TargetKey, int32* OutShooterIndex, uint8* OutEligibility, float* OutDistance) const
{
	if (OutShooterIndex) { *OutShooterIndex = INDEX_NONE; }
	if (OutEligibility) { *OutEligibility = static_cast<uint8>(RTSP9::EEligibility::NoShooter); }
	if (OutDistance) { *OutDistance = 0.0f; }
	if (!IsP9CoordEnabled())
	{
		if (OutEligibility) { *OutEligibility = static_cast<uint8>(RTSP9::EEligibility::Disabled); }
		return false;
	}
	const int32 TargetIdx = FindUnitIndexByKey(TargetKey);
	if (!Units.IsValidIndex(TargetIdx))
	{
		if (OutEligibility) { *OutEligibility = static_cast<uint8>(RTSP9::EEligibility::NoTarget); }
		return false;
	}
	const FUnit& Target = Units[TargetIdx];
	if (!Target.bAlive)
	{
		if (OutEligibility) { *OutEligibility = static_cast<uint8>(RTSP9::EEligibility::TargetDead); }
		return false;
	}
	if (Target.Faction == ERTSCombatFaction::Enemy)
	{
		if (OutEligibility) { *OutEligibility = static_cast<uint8>(RTSP9::EEligibility::SameFaction); }
		return false;
	}
	// Require at least one active G2 soldier with local sight range + real LOS (after the fog faction gate).
	if (!IsP9TargetVisibleToActiveG2(TargetIdx))
	{
		if (OutEligibility) { *OutEligibility = static_cast<uint8>(RTSP9::EEligibility::NotVisible); }
		return false;
	}
	int32 BestFailRank = 99;
	RTSP9::EEligibility BestFail = RTSP9::EEligibility::NoShooter;
	float BestFailDist = 0.0f;
	bool bAnyTrustedAlive = false;
	for (int32 Index = 0; Index < Units.Num(); ++Index)
	{
		const FUnit& Shooter = Units[Index];
		if (Shooter.GroupKey != CombatGroupG7Id || Shooter.Faction != ERTSCombatFaction::Enemy || !IsArmoredVehicleUnit(Shooter))
		{
			continue;
		}
		if (!Shooter.bAlive)
		{
			continue;
		}
		bAnyTrustedAlive = true;
		const bool bWithdrawing = IsSquadRetreating(Shooter.GroupKey);
		// Fog visibility is gated before any target geometry is read (hidden units are never measured).
		const bool bFogVisible = FogState.IsActive() ? ComputeUnitVisibleTo(Shooter.Faction, TargetIdx) : true;
		RTSP9::FSupportCheckInput In;
		In.bEnabled = true;
		In.bShooterAlive = Shooter.bAlive;
		In.bShooterWithdrawing = bWithdrawing;
		In.bTargetIndexValid = true;
		In.bTargetAlive = Target.bAlive;
		In.bOpposingFaction = Target.Faction != Shooter.Faction;
		In.bFogVisible = bFogVisible;
		In.bG2LocalSight = true;
		In.Range = CombatRange;
		if (In.bShooterAlive && !In.bShooterWithdrawing && In.bOpposingFaction && In.bFogVisible && In.bTargetAlive)
		{
			const FVector ShooterLoc = Shooter.Actor.IsValid() ? Shooter.Actor->GetActorLocation() : Shooter.LastLocation;
			const FVector TargetLoc = Target.Actor.IsValid() ? Target.Actor->GetActorLocation() : Target.LastLocation;
			In.Distance = static_cast<float>(FVector::Dist(ShooterLoc, TargetLoc));
			In.bLineOfSight = HasLineOfSightBetween(Index, TargetIdx);
		}
		const RTSP9::EEligibility Elig = RTSP9::EvaluateSupport(In);
		if (Elig == RTSP9::EEligibility::Ok)
		{
			if (OutShooterIndex) { *OutShooterIndex = Index; }
			if (OutEligibility) { *OutEligibility = static_cast<uint8>(Elig); }
			if (OutDistance) { *OutDistance = In.Distance; }
			return true;
		}
		int32 Rank = 5;
		switch (Elig)
		{
		case RTSP9::EEligibility::NotVisible: Rank = 1; break;
		case RTSP9::EEligibility::OutOfRange: Rank = 2; break;
		case RTSP9::EEligibility::NoLineOfSight: Rank = 3; break;
		case RTSP9::EEligibility::ShooterRetreating: Rank = 4; break;
		default: Rank = 5; break;
		}
		if (Rank < BestFailRank)
		{
			BestFailRank = Rank;
			BestFail = Elig;
			BestFailDist = In.Distance;
		}
	}
	if (!bAnyTrustedAlive) { BestFail = RTSP9::EEligibility::NoShooter; }
	if (OutEligibility) { *OutEligibility = static_cast<uint8>(BestFail); }
	if (OutDistance) { *OutDistance = BestFailDist; }
	return false;
}

void URTSCombatSimulation::UpdateP9G2Publish(float Now, const FEnemyAIState& AI, const FVector& Centroid, bool bAllowAcquire)
{
	P9.LastPublishTime = Now;
	const bool bHasState = P9.bRequestActive || P9.bAccepted || P9.AppliedShooterIndex != INDEX_NONE;
	if (!IsP9CoordEnabled())
	{
		if (bHasState) { ++P9.OtherReleases; P9Release(TEXT("coord_disabled"), true); }
		return;
	}
	if (!bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		if (bHasState) { ++P9.OtherReleases; P9Release(TEXT("terminal"), true); }
		return;
	}
	if (IsCampaignBriefingFrozen())
	{
		if (bHasState) { ++P9.OtherReleases; P9Release(TEXT("briefing_freeze"), true); }
		return;
	}
	const UWorld* World = GetWorld();
	if (World && World->IsPaused())
	{
		if (bHasState) { ++P9.OtherReleases; P9Release(TEXT("pause_freeze"), true); }
		return;
	}
	if (bBufferActive || !bAllowAcquire)
	{
		if (bHasState) { ++P9.OtherReleases; P9Release(TEXT("buffer_freeze"), true); }
		return;
	}
	const FName GroupKey = EnemyAIGroupId;
	if (IsSquadRetreating(GroupKey) || CountAliveInfantryInGroup(GroupKey) <= 0)
	{
		if (P9.bRequestActive || P9.bAccepted) { ++P9.G2RetreatReleases; P9Release(TEXT("g2_retreat"), true); }
		return;
	}
	int32 TrustedAlive = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.GroupKey == CombatGroupG7Id && Unit.Faction == ERTSCombatFaction::Enemy && IsArmoredVehicleUnit(Unit) && Unit.bAlive)
		{
			++TrustedAlive;
		}
	}
	if (TrustedAlive <= 0)
	{
		if (P9.bRequestActive || P9.bAccepted) { ++P9.VehicleLostReleases; P9Release(TEXT("vehicle_lost"), true); }
		return;
	}
	// Only naturally visible contacts are enumerated: the fog API's visible-enemy list (never hidden units).
	TArray<FRTSFogVisibleUnit> VisibleEnemies;
	if (FogState.IsActive())
	{
		GetFogVisibleEnemies(ERTSCombatFaction::Enemy, VisibleEnemies);
	}
	else
	{
		for (int32 Other = 0; Other < Units.Num(); ++Other)
		{
			const FUnit& OtherUnit = Units[Other];
			if (!OtherUnit.bAlive || OtherUnit.Faction != ERTSCombatFaction::Friendly)
			{
				continue;
			}
			for (int32 SelfIdx = 0; SelfIdx < Units.Num(); ++SelfIdx)
			{
				const FUnit& Self = Units[SelfIdx];
				if (!Self.bAlive || Self.GroupKey != GroupKey)
				{
					continue;
				}
				const FVector SelfLoc = Self.Actor.IsValid() ? Self.Actor->GetActorLocation() : Self.LastLocation;
				const FVector OtherLoc = OtherUnit.Actor.IsValid() ? OtherUnit.Actor->GetActorLocation() : OtherUnit.LastLocation;
				if (FVector::Dist(SelfLoc, OtherLoc) <= CombatRange && HasLineOfSightBetween(SelfIdx, Other))
				{
					FRTSFogVisibleUnit Entry;
					Entry.UnitKey = OtherUnit.UnitKey;
					Entry.GroupKey = OtherUnit.GroupKey;
					Entry.Location = OtherLoc;
					Entry.Distance = static_cast<float>(FVector::Dist(SelfLoc, OtherLoc));
					VisibleEnemies.Add(Entry);
					break;
				}
			}
		}
	}
	auto CountersForEligibility = [this](RTSP9::EEligibility Elig)
	{
		switch (Elig)
		{
		case RTSP9::EEligibility::NotVisible: ++P9.FogRejects; break;
		case RTSP9::EEligibility::OutOfRange: ++P9.OutOfRangeRejects; break;
		case RTSP9::EEligibility::NoLineOfSight: ++P9.NoLosRejects; break;
		case RTSP9::EEligibility::NoShooter:
		case RTSP9::EEligibility::ShooterRetreating: ++P9.VehicleLostReleases; break;
		case RTSP9::EEligibility::NoTarget:
		case RTSP9::EEligibility::TargetDead: ++P9.TargetLostReleases; break;
		default: ++P9.InvalidRejects; break;
		}
	};
	const FName FocusKey = (AI.bHasTargetMemory && !AI.TargetKey.IsNone()) ? AI.TargetKey : NAME_None;
	const bool bFocusListed = !FocusKey.IsNone() && VisibleEnemies.ContainsByPredicate([FocusKey](const FRTSFogVisibleUnit& Entry) { return Entry.UnitKey == FocusKey; });
	if (!bFocusListed)
	{
		// G2 has no current visible focus: release immediately and fall back to original AI.
		if (P9.bRequestActive || P9.bAccepted) { ++P9.TargetLostReleases; P9Release(TEXT("target_lost"), true); }
		return;
	}
	FName ChosenKey = NAME_None;
	FName ChosenReason = NAME_None;
	if (EvaluateP9TargetForG7(FocusKey, nullptr, nullptr, nullptr))
	{
		ChosenKey = FocusKey;
		ChosenReason = FName(TEXT("g2_focus"));
	}
	else
	{
		// Focus exists for G2 but a trusted G7 vehicle cannot support it: use the nearest both-visible threat that G7 can support.
		double BestDist = TNumericLimits<double>::Max();
		for (const FRTSFogVisibleUnit& Entry : VisibleEnemies)
		{
			if (!EvaluateP9TargetForG7(Entry.UnitKey, nullptr, nullptr, nullptr))
			{
				continue;
			}
			const double Dist = FVector::Dist2D(Centroid, Entry.Location);
			if (Dist < BestDist || (Dist == BestDist && (ChosenKey.IsNone() || Entry.UnitKey.ToString() < ChosenKey.ToString())))
			{
				BestDist = Dist;
				ChosenKey = Entry.UnitKey;
				ChosenReason = FName(TEXT("both_visible_threat"));
			}
		}
		if (ChosenKey.IsNone())
		{
			uint8 EligByte = 0;
			EvaluateP9TargetForG7(FocusKey, nullptr, &EligByte, nullptr);
			const RTSP9::EEligibility Elig = static_cast<RTSP9::EEligibility>(EligByte);
			if (P9.bRequestActive || P9.bAccepted)
			{
				CountersForEligibility(Elig);
				P9Release(RTSP9::ReasonFromEligibility(Elig), true);
			}
			return;
		}
	}
	if (P9.bRequestActive && P9.RequestedTargetKey == ChosenKey)
	{
		// Same target still published: dedupe, never re-issue a repeated request or give repeated orders.
		++P9.RepeatSuppressedCount;
		return;
	}
	const FName PrevRequest = P9.RequestedTargetKey;
	const bool bHadActiveRequest = P9.bRequestActive;
	P9.bRequestActive = true;
	P9.RequestedTargetKey = ChosenKey;
	P9.RequestedReason = ChosenReason;
	P9.LastRequestTime = Now;
	++P9.RequestCount;
	++P9.RequestSerial;
	UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f request source=%s target=%s reason=%s prev=%s g2Focus=%s g2Soldiers=%d"),
		Now, *GroupKey.ToString(), *ChosenKey.ToString(), *ChosenReason.ToString(), bHadActiveRequest ? *PrevRequest.ToString() : TEXT("none"),
		*FocusKey.ToString(), CountAliveInfantryInGroup(GroupKey));
}

void URTSCombatSimulation::UpdateP9Acceptance(bool bAllowAcquire)
{
	const bool bAnyState = P9.bRequestActive || P9.bAccepted || P9.AppliedShooterIndex != INDEX_NONE;
	if (!IsP9CoordEnabled())
	{
		if (bAnyState) { ++P9.OtherReleases; P9Release(TEXT("coord_disabled"), true); }
		return;
	}
	if (!bScenarioStarted || Outcome != ERTSCombatOutcome::Ongoing)
	{
		if (bAnyState) { ++P9.OtherReleases; P9Release(TEXT("terminal"), true); }
		return;
	}
	if (IsCampaignBriefingFrozen())
	{
		if (bAnyState) { ++P9.OtherReleases; P9Release(TEXT("briefing_freeze"), true); }
		return;
	}
	if (!bAllowAcquire)
	{
		if (bAnyState) { ++P9.OtherReleases; P9Release(TEXT("buffer_freeze"), true); }
		return;
	}
	if (IsSquadRetreating(EnemyAIGroupId) || CountAliveInfantryInGroup(EnemyAIGroupId) <= 0)
	{
		if (bAnyState) { ++P9.G2RetreatReleases; P9Release(IsSquadRetreating(EnemyAIGroupId) ? FName(TEXT("g2_retreat")) : FName(TEXT("g2_gone")), true); }
		return;
	}
	const FEnemyAIState* G2AuthAI = EnemyAIStates.Find(EnemyAIGroupId);
	if (!G2AuthAI || !G2AuthAI->bHasTargetMemory || G2AuthAI->TargetKey.IsNone())
	{
		if (bAnyState) { ++P9.G2NoAuthReleases; P9Release(TEXT("g2_no_auth"), true); }
		return;
	}
	int32 TrustedAlive = 0;
	bool bTrustedRetreating = false;
	for (const FUnit& Unit : Units)
	{
		if (Unit.GroupKey == CombatGroupG7Id && Unit.Faction == ERTSCombatFaction::Enemy && IsArmoredVehicleUnit(Unit) && Unit.bAlive)
		{
			++TrustedAlive;
			if (IsSquadRetreating(Unit.GroupKey)) { bTrustedRetreating = true; }
		}
	}
	if (TrustedAlive <= 0)
	{
		if (bAnyState) { ++P9.VehicleLostReleases; P9Release(TEXT("vehicle_lost"), true); }
		return;
	}
	if (bTrustedRetreating)
	{
		if (bAnyState) { ++P9.VehicleLostReleases; P9Release(TEXT("vehicle_retreat"), true); }
		return;
	}
	if (!P9.bRequestActive || P9.RequestedTargetKey.IsNone())
	{
		if (P9.bAccepted) { ++P9.TargetLostReleases; P9Release(TEXT("target_lost"), true); }
		return;
	}
	int32 ShooterIdx = INDEX_NONE;
	uint8 EligByte = 0;
	float Dist = 0.0f;
	if (!EvaluateP9TargetForG7(P9.RequestedTargetKey, &ShooterIdx, &EligByte, &Dist))
	{
		const RTSP9::EEligibility Elig = static_cast<RTSP9::EEligibility>(EligByte);
		switch (Elig)
		{
		case RTSP9::EEligibility::NotVisible: ++P9.FogRejects; break;
		case RTSP9::EEligibility::OutOfRange: ++P9.OutOfRangeRejects; break;
		case RTSP9::EEligibility::NoLineOfSight: ++P9.NoLosRejects; break;
		case RTSP9::EEligibility::NoShooter:
		case RTSP9::EEligibility::ShooterRetreating: ++P9.VehicleLostReleases; break;
		case RTSP9::EEligibility::NoTarget:
		case RTSP9::EEligibility::TargetDead: ++P9.TargetLostReleases; break;
		default: ++P9.InvalidRejects; break;
		}
		P9Release(RTSP9::ReasonFromEligibility(Elig), true);
		return;
	}
	if (!Units.IsValidIndex(ShooterIdx))
	{
		if (bAnyState) { ++P9.VehicleLostReleases; P9Release(TEXT("vehicle_lost"), true); }
		return;
	}
	// If a previously accepted target is no longer locally legal (while G2 already requested another), drop the old one first.
	if (P9.bAccepted && P9.AcceptedTargetKey != P9.RequestedTargetKey)
	{
		uint8 OldEligByte = 0;
		if (!EvaluateP9TargetForG7(P9.AcceptedTargetKey, nullptr, &OldEligByte, nullptr))
		{
			const FName OldKey = P9.AcceptedTargetKey;
			const FName OldReason = RTSP9::ReasonFromEligibility(static_cast<RTSP9::EEligibility>(OldEligByte));
			P9ClearAppliedSelection();
			P9.bAccepted = false;
			P9.AcceptedTargetKey = NAME_None;
			P9.AcceptedSinceTime = -1.0f;
			P9.LastReleaseReason = OldReason;
			P9.LastReleaseTime = ElapsedSeconds;
			++P9.ReleaseCount;
			UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f release target=%s accepted=%s reason=%s hadRequest=1 hadAccept=1"),
				ElapsedSeconds, *OldKey.ToString(), *OldKey.ToString(), *OldReason.ToString());
		}
	}
	const RTSP9::EAcceptDecision Decision = RTSP9::DecideAccept(true, P9.RequestedTargetKey, P9.AcceptedTargetKey,
		P9.bAccepted, ElapsedSeconds, P9.AcceptedSinceTime, RTSP9::MinSwitchIntervalSeconds);
	if (Decision == RTSP9::EAcceptDecision::Dedupe)
	{
		return;
	}
	if (Decision == RTSP9::EAcceptDecision::DebounceReject)
	{
		if (P9.LastRejectRequestSerial != P9.RequestSerial)
		{
			P9.LastRejectRequestSerial = P9.RequestSerial;
			++P9.AcceptRejectDebounceCount;
			UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f switch_debounce keep=%s requested=%s dwell=%.2f min=%.2f"),
				ElapsedSeconds, *P9.AcceptedTargetKey.ToString(), *P9.RequestedTargetKey.ToString(),
				ElapsedSeconds - P9.AcceptedSinceTime, RTSP9::MinSwitchIntervalSeconds);
		}
		return;
	}
	if (Decision != RTSP9::EAcceptDecision::Accept)
	{
		return;
	}
	if (P9.bAccepted && P9.AcceptedTargetKey != P9.RequestedTargetKey)
	{
		++P9.SwitchCount;
		++P9.ReleaseCount;
		P9.LastReleaseReason = FName(TEXT("switch_target"));
		P9.LastReleaseTime = ElapsedSeconds;
		UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f release target=%s accepted=%s reason=switch_target hadRequest=1 hadAccept=1"),
			ElapsedSeconds, *P9.RequestedTargetKey.ToString(), *P9.AcceptedTargetKey.ToString());
	}
	P9ClearAppliedSelection();
	P9.bAccepted = true;
	P9.AcceptedTargetKey = P9.RequestedTargetKey;
	P9.AcceptedSinceTime = ElapsedSeconds;
	P9.LastAcceptTime = ElapsedSeconds;
	++P9.AcceptCount;
	UE_LOG(LogTemp, Warning, TEXT("[P9Coord] t=%.2f accept shooter=%s target=%s dist=%.0f reason=%s requestSerial=%llu"),
		ElapsedSeconds, *Units[ShooterIdx].UnitKey.ToString(), *P9.AcceptedTargetKey.ToString(), Dist,
		*P9.RequestedReason.ToString(), static_cast<unsigned long long>(P9.RequestSerial));
}

void URTSCombatSimulation::ApplyP9ToTrustedG7Unit(int32 UnitIndex)
{
	if (!Units.IsValidIndex(UnitIndex))
	{
		return;
	}
	FUnit& Unit = Units[UnitIndex];
	if (!P9.bAccepted || P9.AcceptedTargetKey.IsNone() || !IsP9CoordEnabled())
	{
		Unit.bP9SelectedTarget = false;
		if (P9.AppliedShooterIndex == UnitIndex) { P9ClearAppliedSelection(); }
		return;
	}
	int32 ShooterIdx = INDEX_NONE;
	uint8 EligByte = 0;
	float Dist = 0.0f;
	if (!EvaluateP9TargetForG7(P9.AcceptedTargetKey, &ShooterIdx, &EligByte, &Dist) || ShooterIdx != UnitIndex)
	{
		// Not locally legal for this vehicle right now: release the P9-selected target so original fire control falls back.
		Unit.bP9SelectedTarget = false;
		if (P9.AppliedShooterIndex == UnitIndex) { P9ClearAppliedSelection(); }
		return;
	}
	const int32 TargetIdx = FindUnitIndexByKey(P9.AcceptedTargetKey);
	if (!Units.IsValidIndex(TargetIdx))
	{
		Unit.bP9SelectedTarget = false;
		if (P9.AppliedShooterIndex == UnitIndex) { P9ClearAppliedSelection(); }
		return;
	}
	const FName TargetKey = Units[TargetIdx].UnitKey;
	const bool bPreviouslyOwned = (P9.AppliedShooterIndex == UnitIndex && P9.AppliedTargetKey == TargetKey);
	if (Unit.TargetIndex != TargetIdx)
	{
		// P9 actually selects/assigns this target now: this is the only path that marks support-fire ownership.
		Unit.TargetIndex = TargetIdx;
		Unit.bP9SelectedTarget = true;
		P9.AppliedShooterIndex = UnitIndex;
		P9.AppliedTargetKey = TargetKey;
		EmitEvent(ERTSCombatEventType::TargetAcquired, Unit.UnitKey, TargetKey, Dist,
			FString::Printf(TEXT("P9 coordinated support target %s"), *P9.AcceptedTargetKey.ToString()));
	}
	else if (bPreviouslyOwned)
	{
		// Same P9-owned target preserved across this refresh while it stays locally legal.
		Unit.bP9SelectedTarget = true;
	}
	else
	{
		// Autonomous target happens to share the accepted key: P9 did not select it; never count as support fire.
		Unit.bP9SelectedTarget = false;
	}
}

FRTSP9CoordSnapshot URTSCombatSimulation::GetP9CoordSnapshot() const
{
	FRTSP9CoordSnapshot Out;
	Out.bEnabled = IsP9CoordEnabled();
	Out.bRequestActive = P9.bRequestActive;
	Out.bAccepted = P9.bAccepted;
	Out.RequestedTargetKey = P9.RequestedTargetKey;
	Out.AcceptedTargetKey = P9.AcceptedTargetKey;
	Out.RequestedReason = P9.RequestedReason;
	Out.LastReleaseReason = P9.LastReleaseReason;
	Out.LastRequestTime = P9.LastRequestTime;
	Out.LastAcceptTime = P9.LastAcceptTime;
	Out.LastReleaseTime = P9.LastReleaseTime;
	Out.AcceptedSinceTime = P9.AcceptedSinceTime;
	Out.RequestCount = P9.RequestCount;
	Out.RepeatSuppressedCount = P9.RepeatSuppressedCount;
	Out.AcceptCount = P9.AcceptCount;
	Out.AcceptRejectDebounceCount = P9.AcceptRejectDebounceCount;
	Out.SwitchCount = P9.SwitchCount;
	Out.ReleaseCount = P9.ReleaseCount;
	Out.InvalidRejects = P9.InvalidRejects;
	Out.OutOfRangeRejects = P9.OutOfRangeRejects;
	Out.NoLosRejects = P9.NoLosRejects;
	Out.FogRejects = P9.FogRejects;
	Out.G2RetreatReleases = P9.G2RetreatReleases;
	Out.VehicleLostReleases = P9.VehicleLostReleases;
	Out.TargetLostReleases = P9.TargetLostReleases;
	Out.OtherReleases = P9.OtherReleases;
	Out.G2NoAuthReleases = P9.G2NoAuthReleases;
	Out.bCoordinatedSelectionActive = P9.bAccepted && P9.AppliedShooterIndex != INDEX_NONE && !P9.AppliedTargetKey.IsNone();
	if (Out.bCoordinatedSelectionActive && Units.IsValidIndex(P9.AppliedShooterIndex))
	{
		Out.CoordinatedShooterKey = Units[P9.AppliedShooterIndex].UnitKey;
	}
	Out.G2InfantryAlive = CountAliveInfantryInGroup(EnemyAIGroupId);
	Out.bG2Retreating = IsSquadRetreating(EnemyAIGroupId);
	Out.bG7Retreating = IsSquadRetreating(CombatGroupG7Id);
	Out.SupportFireAttempts = P9.SupportFireAttempts;
	Out.SupportShots = P9.SupportShots;
	Out.SupportHits = P9.SupportHits;
	Out.SupportDamageApplied = P9.SupportDamageApplied;
	Out.SupportKills = P9.SupportKills;
	Out.LastFireTargetKey = P9.LastFireTargetKey;
	Out.LastFireTime = P9.LastFireTime;
	Out.LastFireDamage = P9.LastFireDamage;
	for (const FUnit& Unit : Units)
	{
		if (Unit.GroupKey == CombatGroupG7Id && Unit.Faction == ERTSCombatFaction::Enemy && IsArmoredVehicleUnit(Unit) && Unit.bAlive)
		{
			++Out.G7TrustedAlive;
		}
	}
	const FName TargetKey = P9.bRequestActive ? P9.RequestedTargetKey : (P9.bAccepted ? P9.AcceptedTargetKey : NAME_None);
	const int32 TargetIdx = FindUnitIndexByKey(TargetKey);
	if (Units.IsValidIndex(TargetIdx))
	{
		const FUnit& TargetUnit = Units[TargetIdx];
		const bool bTargetAliveOpposing = TargetUnit.bAlive && TargetUnit.Faction != ERTSCombatFaction::Enemy;
		// Real-time legality read-only: faction visibility is gated before any coordinate/LOS read.
		const bool bFactionVisible = bTargetAliveOpposing
			&& (!FogState.IsActive() || ComputeUnitVisibleTo(ERTSCombatFaction::Enemy, TargetIdx));
		Out.bTargetVisibleToG2 = bFactionVisible;
		if (bFactionVisible)
		{
			Out.bG2LocalSight = IsP9TargetVisibleToActiveG2(TargetIdx);
			float BestDist = 0.0f;
			const FVector TargetLoc = TargetUnit.Actor.IsValid() ? TargetUnit.Actor->GetActorLocation() : TargetUnit.LastLocation;
			for (int32 Index = 0; Index < Units.Num(); ++Index)
			{
				const FUnit& Unit = Units[Index];
				if (Unit.GroupKey != CombatGroupG7Id || Unit.Faction != ERTSCombatFaction::Enemy || !IsArmoredVehicleUnit(Unit) || !Unit.bAlive)
				{
					continue;
				}
				const FVector ShooterLoc = Unit.Actor.IsValid() ? Unit.Actor->GetActorLocation() : Unit.LastLocation;
				const float Dist = static_cast<float>(FVector::Dist(ShooterLoc, TargetLoc));
				if (BestDist <= 0.0f || Dist < BestDist) { BestDist = Dist; }
				if (Dist <= CombatRange) { Out.bTargetInRange = true; }
				const bool bLos = HasLineOfSightBetween(Index, TargetIdx);
				if (bLos) { Out.bTargetLineOfSight = true; }
				if (bLos && Dist <= CombatRange) { Out.bTargetVisibleToG7 = true; }
			}
			Out.TargetDistanceToG7 = BestDist;
		}
	}
	return Out;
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
	UpdateVehicleTurrets();
	UpdateEnemyAI(Dt, bAllowAcquire);
	UpdateP9SquadDispatch(Dt, bAllowAcquire);
	if (bAllowAcquire && Outcome == ERTSCombatOutcome::Ongoing)
	{
		for (int32 Index = 0; Index < Units.Num() && Outcome == ERTSCombatOutcome::Ongoing; ++Index)
		{
			FUnit& Unit = Units[Index];
			if (!Unit.bAlive || IsSquadRetreating(Unit.GroupKey) || !Units.IsValidIndex(Unit.TargetIndex) || !Units[Unit.TargetIndex].bAlive)
			{
				continue;
			}
			const bool bVehicle = IsArmoredVehicleUnit(Unit);
			const bool bAntiArmorVsVehicle = !bVehicle && IsAntiArmorUnit(Unit) && IsArmoredVehicleUnit(Units[Unit.TargetIndex]);
			if (Unit.FireCooldown <= 0.0f && (bVehicle || bAntiArmorVsVehicle || Unit.Energy >= EnergyCostPerPulse))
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
	// P7 supply income settles on the same game clock after this step's garrison and outcome settlement.
	UpdateSupplyState(EffectiveMatchDeltaSeconds);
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
			if (Unit.bAlive) { ++Snapshot.FriendlyAlive; }
		}
		else
		{
			++Snapshot.EnemyTotal;
			if (Unit.bAlive) { ++Snapshot.EnemyAlive; }
		}
	}
	// P8: registered G5/G6 units form a separate extra establishment outside the original G1/G3/G4 roster.
	int32 P8ExtraEstablishment = 0;
	for (const FUnit& Unit : Units)
	{
		if (Unit.Faction == ERTSCombatFaction::Friendly && (Unit.GroupKey == CombatGroupG5Id || Unit.GroupKey == CombatGroupG6Id))
		{
			++P8ExtraEstablishment;
		}
	}
	bool bFriendlyG1Present = false;
	bool bFriendlyG3Present = false;
	bool bFriendlyG4Present = false;
	for (const TPair<FName, FSquadState>& Pair : Squads)
	{
		if (Pair.Value.Faction != ERTSCombatFaction::Friendly) { continue; }
		if (Pair.Key == FName(TEXT("P02_Combat_G1"))) { bFriendlyG1Present = true; }
		else if (Pair.Key == FName(TEXT("P02_Combat_G3"))) { bFriendlyG3Present = true; }
		else if (Pair.Key == RTSSupply::ReinforcementGroup()) { bFriendlyG4Present = true; }
	}
	Snapshot.FriendlyTotal += RTSSupply::ComputeFriendlyRosterCap(bFriendlyG1Present, bFriendlyG3Present, bFriendlyG4Present, Supply.bReinforcementUsed)
		+ P8ExtraEstablishment;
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
		const int32 FriendlyInfantryAlive = CountAliveInfantry(ERTSCombatFaction::Friendly);
		const double TickSeconds = FMath::Max(0.0001, CampaignConfig.TickSeconds);
		const int32 MatchTicks = FMath::Max(1, CampaignConfig.MatchTicks);
		const int32 RequiredUnits = FriendlyInfantryAlive > 0
			? FMath::Min(FMath::Max(1, CampaignConfig.EvacRequiredUnits), FriendlyInfantryAlive) : 0;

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
			bBriefingActive, bFriendlyPresent, bEnemyPresent, EvacEligible, FriendlyInfantryAlive);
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

static void RunRTSP9ProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP9Probe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSP9Probe")));
	};
	auto Support = [](bool bEnabled, bool bShooterAlive, bool bWithdrawing, bool bIdxValid, bool bTargetAlive,
		bool bOpposing, float Dist, float Range, bool bLos, bool bFog, bool bG2Sight)
	{
		RTSP9::FSupportCheckInput In;
		In.bEnabled = bEnabled;
		In.bShooterAlive = bShooterAlive;
		In.bShooterWithdrawing = bWithdrawing;
		In.bTargetIndexValid = bIdxValid;
		In.bTargetAlive = bTargetAlive;
		In.bOpposingFaction = bOpposing;
		In.Distance = Dist;
		In.Range = Range;
		In.bLineOfSight = bLos;
		In.bFogVisible = bFog;
		In.bG2LocalSight = bG2Sight;
		return RTSP9::EvaluateSupport(In);
	};

	// 1. CVar readable (not modified by probe) + pure support eligibility matrix (alive/retreat/range/local LOS/fog/G2 local sight).
	{
		const int32 RawCvar = CVarRTSP9Coord.GetValueOnGameThread();
		using RTSP9::EEligibility;
		const bool bOk = Support(true, true, false, true, true, true, 1000.0f, 2600.0f, true, true, true) == EEligibility::Ok
			&& Support(true, true, false, true, true, true, 2600.0f, 2600.0f, true, true, true) == EEligibility::Ok
			&& Support(false, true, false, true, true, true, 1000.0f, 2600.0f, true, true, true) == EEligibility::Disabled
			&& Support(true, false, false, true, true, true, 1000.0f, 2600.0f, true, true, true) == EEligibility::NoShooter
			&& Support(true, true, true, true, true, true, 1000.0f, 2600.0f, true, true, true) == EEligibility::ShooterRetreating
			&& Support(true, true, false, false, true, true, 1000.0f, 2600.0f, true, true, true) == EEligibility::NoTarget
			&& Support(true, true, false, true, false, true, 1000.0f, 2600.0f, true, true, true) == EEligibility::TargetDead
			&& Support(true, true, false, true, true, false, 1000.0f, 2600.0f, true, true, true) == EEligibility::SameFaction
			&& Support(true, true, false, true, true, true, 2600.1f, 2600.0f, true, true, true) == EEligibility::OutOfRange
			&& Support(true, true, false, true, true, true, 1000.0f, 2600.0f, false, true, true) == EEligibility::NoLineOfSight
			&& Support(true, true, false, true, true, true, 1000.0f, 2600.0f, true, false, true) == EEligibility::NotVisible
			&& Support(true, true, false, true, true, true, 1000.0f, 2600.0f, true, true, false) == EEligibility::NotVisible;
		Expect(TEXT("cvar_and_eligibility_matrix"), (RawCvar == 0 || RawCvar == 1) && bOk,
			FString::Printf(TEXT("cvarRTS.P9Coord=%d defaultEnabled=%d matrix=%d"), RawCvar, RawCvar != 0 ? 1 : 0, bOk ? 1 : 0));
	}

	// 1b. Pure support-fire attribution guard: autonomous same-key target must never count as P9 support fire.
	{
		const FName A(TEXT("BlueA"));
		const FName B(TEXT("BlueB"));
		const bool bOk = RTSP9::IsP9SelectedSupportShot(true, true, true, true, A, A)
			&& !RTSP9::IsP9SelectedSupportShot(true, true, false, true, A, A)
			&& !RTSP9::IsP9SelectedSupportShot(true, true, true, false, A, A)
			&& !RTSP9::IsP9SelectedSupportShot(true, true, true, true, A, B)
			&& !RTSP9::IsP9SelectedSupportShot(false, true, true, true, A, A)
			&& !RTSP9::IsP9SelectedSupportShot(true, false, true, true, A, A);
		Expect(TEXT("support_selection_guard"), bOk, FString::Printf(TEXT("selectedOnly=%d"), bOk ? 1 : 0));
	}

	// 2. Pure accept/debounce/dedupe decisions: same accepted target dedupes, fast switch waits for dwell, elapsed dwell switches.
	{
		using RTSP9::EAcceptDecision;
		const FName A(TEXT("BlueA"));
		const FName B(TEXT("BlueB"));
		const EAcceptDecision DDisabled = RTSP9::DecideAccept(false, A, NAME_None, false, 10.0f, -1.0f, 1.5f);
		const EAcceptDecision DNone = RTSP9::DecideAccept(true, NAME_None, NAME_None, false, 10.0f, -1.0f, 1.5f);
		const EAcceptDecision DAccept = RTSP9::DecideAccept(true, A, NAME_None, false, 10.0f, -1.0f, 1.5f);
		const EAcceptDecision DDedupe = RTSP9::DecideAccept(true, A, A, true, 10.4f, 10.0f, 1.5f);
		const EAcceptDecision DDebounce = RTSP9::DecideAccept(true, B, A, true, 11.0f, 10.0f, 1.5f);
		const EAcceptDecision DSwitch = RTSP9::DecideAccept(true, B, A, true, 11.6f, 10.0f, 1.5f);
		const bool bOk = DDisabled == EAcceptDecision::Disabled && DNone == EAcceptDecision::NoRequest
			&& DAccept == EAcceptDecision::Accept && DDedupe == EAcceptDecision::Dedupe
			&& DDebounce == EAcceptDecision::DebounceReject && DSwitch == EAcceptDecision::Accept;
		Expect(TEXT("accept_debounce_dedupe"), bOk,
			FString::Printf(TEXT("disabled=%s none=%s accept=%s dedupe=%s debounce=%s switchAfterDwell=%s"),
				RTSP9::AcceptDecisionName(DDisabled), RTSP9::AcceptDecisionName(DNone), RTSP9::AcceptDecisionName(DAccept),
				RTSP9::AcceptDecisionName(DDedupe), RTSP9::AcceptDecisionName(DDebounce), RTSP9::AcceptDecisionName(DSwitch)));
	}

	// 3. Live read-only report: actual runtime coordination stats (no mutation, no reset, hidden units never inspected).
	{
		URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		bool bOk = false;
		FString Detail = TEXT("no simulation");
		if (Simulation)
		{
			const FRTSP9CoordSnapshot S = Simulation->GetP9CoordSnapshot();
			bool bInvariants = true;
			if (!S.bEnabled && (S.bAccepted || S.bRequestActive || S.bCoordinatedSelectionActive)) { bInvariants = false; }
			if (S.bRequestActive && S.RequestedTargetKey.IsNone()) { bInvariants = false; }
			if (S.bAccepted && (S.AcceptedTargetKey.IsNone() || !S.bRequestActive)) { bInvariants = false; }
			if (S.SupportHits > S.SupportShots || S.SupportShots > S.SupportFireAttempts) { bInvariants = false; }
			if (S.RequestCount < 0 || S.AcceptCount < 0 || S.ReleaseCount < 0 || S.RepeatSuppressedCount < 0) { bInvariants = false; }
			if (S.SupportDamageApplied < 0.0f || !FMath::IsFinite(S.SupportDamageApplied)) { bInvariants = false; }
			if (S.bTargetVisibleToG7 && (!S.bTargetInRange || !S.bTargetLineOfSight)) { bInvariants = false; }
			if ((S.bTargetInRange || S.bTargetLineOfSight || S.bTargetVisibleToG7) && (!S.bTargetVisibleToG2 || S.G7TrustedAlive <= 0)) { bInvariants = false; }
			if (S.bG2LocalSight && !S.bTargetVisibleToG2) { bInvariants = false; }
			if (S.bCoordinatedSelectionActive && (!S.bAccepted || S.CoordinatedShooterKey.IsNone())) { bInvariants = false; }
			bOk = bInvariants;
			Detail = FString::Printf(TEXT("enabled=%d request=%d accepted=%d reqTarget=%s reqReason=%s accTarget=%s lastRelease=%s requests=%d repeatSuppressed=%d accepts=%d debounceRejects=%d switches=%d releases=%d invalid=%d outOfRange=%d noLos=%d fog=%d g2Retreat=%d vehLost=%d targetLost=%d g2NoAuth=%d other=%d g2Alive=%d g2Retreating=%d g7Alive=%d g7Retreating=%d tgtVisEnemy=%d g2LocalSight=%d tgtVisG7=%d tgtRange=%d tgtLos=%d tgtDist=%.0f selActive=%d selShooter=%s fireAttempts=%d supportShots=%d supportHits=%d supportDmg=%.0f supportKills=%d lastFireTarget=%s lastFireT=%.2f lastFireDmg=%.0f"),
				S.bEnabled ? 1 : 0, S.bRequestActive ? 1 : 0, S.bAccepted ? 1 : 0,
				S.RequestedTargetKey.IsNone() ? TEXT("none") : *S.RequestedTargetKey.ToString(),
				S.RequestedReason.IsNone() ? TEXT("none") : *S.RequestedReason.ToString(),
				S.AcceptedTargetKey.IsNone() ? TEXT("none") : *S.AcceptedTargetKey.ToString(),
				S.LastReleaseReason.IsNone() ? TEXT("none") : *S.LastReleaseReason.ToString(),
				S.RequestCount, S.RepeatSuppressedCount, S.AcceptCount, S.AcceptRejectDebounceCount, S.SwitchCount, S.ReleaseCount,
				S.InvalidRejects, S.OutOfRangeRejects, S.NoLosRejects, S.FogRejects, S.G2RetreatReleases, S.VehicleLostReleases,
				S.TargetLostReleases, S.G2NoAuthReleases, S.OtherReleases, S.G2InfantryAlive, S.bG2Retreating ? 1 : 0, S.G7TrustedAlive, S.bG7Retreating ? 1 : 0,
				S.bTargetVisibleToG2 ? 1 : 0, S.bG2LocalSight ? 1 : 0, S.bTargetVisibleToG7 ? 1 : 0, S.bTargetInRange ? 1 : 0, S.bTargetLineOfSight ? 1 : 0,
				S.TargetDistanceToG7, S.bCoordinatedSelectionActive ? 1 : 0, S.CoordinatedShooterKey.IsNone() ? TEXT("none") : *S.CoordinatedShooterKey.ToString(),
				S.SupportFireAttempts, S.SupportShots, S.SupportHits, S.SupportDamageApplied, S.SupportKills,
				S.LastFireTargetKey.IsNone() ? TEXT("none") : *S.LastFireTargetKey.ToString(), S.LastFireTime, S.LastFireDamage);
		}
		Expect(TEXT("live_readonly_report"), bOk, Detail);
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP9Probe] %s %d/%d checks (pure eligibility/debounce/dedupe + read-only live coordination report; live match untouched)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSP9Probe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSP9Probe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSP9ProbeCommand(
	TEXT("RTS.P9Probe"),
	TEXT("Read-only P9 probe: RTS.P9Coord value, pure G7 support eligibility/debounce checks + live G2->G7 coordination stats"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSP9ProbeCommand));

static void RunRTSP9TacticsProbeCommand(const TArray<FString>& Args, UWorld* World)
{
	int32 Passed = 0;
	int32 Total = 0;
	auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++Total;
		if (bOk) { ++Passed; }
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP9TacticsProbe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
			bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSP9TacticsProbe")));
	};
	using namespace RTSP9Tactics;
	auto MakeSquad = [](const TCHAR* Key, const FVector& Location, int32 Alive, int32 InitialAlive, float Suppression, float Morale)
	{
		FSquadSituation Squad;
		Squad.GroupKey = FName(Key);
		Squad.Centroid = Location;
		Squad.Alive = Alive;
		Squad.InitialAlive = InitialAlive;
		Squad.Suppression = Suppression;
		Squad.Morale = Morale;
		return Squad;
	};
	auto MakeContext = [](bool bAddContact, const FVector& ContactLocation, float Age, bool bVisible)
	{
		FContext Context;
		Context.ObjectiveCenter = FVector(0.0, 0.0, 0.0);
		Context.ObjectiveRadius = 520.0f;
		Context.bHasObjective = true;
		Context.MemorySeconds = 6.0f;
		if (bAddContact)
		{
			FKnownContact Contact;
			Contact.UnitKey = FName(TEXT("BlueContact"));
			Contact.Location = ContactLocation;
			Contact.Age = Age;
			Contact.bVisible = bVisible;
			Context.Contacts.Add(Contact);
		}
		return Context;
	};
	const TArray<FClaim> NoClaims;
	const FSquadSituation WeakNear = MakeSquad(TEXT("Near"), FVector(-600.0, 0.0, 0.0), 1, 3, 75.0f, 30.0f);
	const FSquadSituation StrongFar = MakeSquad(TEXT("Far"), FVector(-4500.0, 0.0, 0.0), 3, 3, 0.0f, 100.0f);
	const FContext CtxVis = MakeContext(true, FVector(-1500.0, 800.0, 0.0), 0.0f, true);
	const FContext CtxMirror = MakeContext(true, FVector(-1500.0, -800.0, 0.0), 0.0f, true);
	const FContext CtxEmpty = MakeContext(false, FVector::ZeroVector, 0.0f, false);
	const FContext CtxStale = MakeContext(true, FVector(-1500.0, 800.0, 0.0), 7.0f, false);
	const FContext CtxMemory = MakeContext(true, FVector(-1500.0, 800.0, 0.0), 2.0f, false);

	// 1. Role candidates derive from situation: weak/close unit holds the public objective, strong far unit with fresh intel flanks.
	{
		TArray<FSquadSituation> Squads;
		TArray<FDecision> Decisions;
		Squads.Add(WeakNear);
		PlanAssignments(Squads, CtxVis, NoClaims, Decisions);
		const bool bWeakHold = Decisions.Num() == 1 && Decisions[0].Role == ERole::Hold;
		Squads[0] = StrongFar;
		PlanAssignments(Squads, CtxVis, NoClaims, Decisions);
		const bool bStrongFlank = Decisions.Num() == 1 && Decisions[0].Role == ERole::Flank
			&& Decisions[0].Side == -1 && FMath::IsNearlyEqual(Decisions[0].Desired.Y, -940.0, 5.0);
		Expect(TEXT("situation_roles"), bWeakHold && bStrongFlank,
			FString::Printf(TEXT("weakNearRole=%s strongFarRole=%s strongSide=%d strongDest=(%.0f,%.0f)"),
				bWeakHold ? TEXT("hold") : TEXT("other"), bStrongFlank ? TEXT("flank") : TEXT("other"),
				Decisions.Num() > 0 ? Decisions[0].Side : 0, Decisions.Num() > 0 ? Decisions[0].Desired.X : 0.0f, Decisions.Num() > 0 ? Decisions[0].Desired.Y : 0.0f));
	}

	// 2. Mirrored enemy contacts flip flank side (relative geometry, never squad id).
	{
		TArray<FSquadSituation> Squads;
		TArray<FDecision> DecisionsA;
		TArray<FDecision> DecisionsB;
		Squads.Add(StrongFar);
		PlanAssignments(Squads, CtxVis, NoClaims, DecisionsA);
		PlanAssignments(Squads, CtxMirror, NoClaims, DecisionsB);
		const bool bOk = DecisionsA.Num() == 1 && DecisionsB.Num() == 1
			&& DecisionsA[0].Role == ERole::Flank && DecisionsB[0].Role == ERole::Flank
			&& DecisionsA[0].Side == -1 && DecisionsB[0].Side == 1
			&& FMath::IsNearlyEqual(DecisionsA[0].Desired.X, DecisionsB[0].Desired.X, 1.0)
			&& FMath::IsNearlyEqual(DecisionsA[0].Desired.Y, -DecisionsB[0].Desired.Y, 1.0);
		Expect(TEXT("mirror_contacts_flip_side"), bOk,
			FString::Printf(TEXT("a=(role%s side=%d dest=%.0f,%.0f) b=(role%s side=%d dest=%.0f,%.0f)"),
				DecisionsA.Num() > 0 ? RoleName(DecisionsA[0].Role) : TEXT("none"), DecisionsA.Num() > 0 ? DecisionsA[0].Side : 0,
				DecisionsA.Num() > 0 ? DecisionsA[0].Desired.X : 0.0f, DecisionsA.Num() > 0 ? DecisionsA[0].Desired.Y : 0.0f,
				DecisionsB.Num() > 0 ? RoleName(DecisionsB[0].Role) : TEXT("none"), DecisionsB.Num() > 0 ? DecisionsB[0].Side : 0,
				DecisionsB.Num() > 0 ? DecisionsB[0].Desired.X : 0.0f, DecisionsB.Num() > 0 ? DecisionsB[0].Desired.Y : 0.0f));
	}

	// 3. Swapping positions/stats between two keys keeps missions attached to the situation, not the squad number.
	{
		TArray<FSquadSituation> Before;
		Before.Add(MakeSquad(TEXT("P02_Combat_G8"), WeakNear.Centroid, WeakNear.Alive, WeakNear.InitialAlive, WeakNear.Suppression, WeakNear.Morale));
		Before.Add(MakeSquad(TEXT("P02_Combat_G9"), StrongFar.Centroid, StrongFar.Alive, StrongFar.InitialAlive, StrongFar.Suppression, StrongFar.Morale));
		TArray<FSquadSituation> After;
		After.Add(MakeSquad(TEXT("P02_Combat_G8"), StrongFar.Centroid, StrongFar.Alive, StrongFar.InitialAlive, StrongFar.Suppression, StrongFar.Morale));
		After.Add(MakeSquad(TEXT("P02_Combat_G9"), WeakNear.Centroid, WeakNear.Alive, WeakNear.InitialAlive, WeakNear.Suppression, WeakNear.Morale));
		TArray<FDecision> DB;
		TArray<FDecision> DA;
		PlanAssignments(Before, CtxVis, NoClaims, DB);
		PlanAssignments(After, CtxVis, NoClaims, DA);
		const FDecision* NearBefore = DB.FindByPredicate([](const FDecision& D) { return D.GroupKey == FName(TEXT("P02_Combat_G8")); });
		const FDecision* FarBefore = DB.FindByPredicate([](const FDecision& D) { return D.GroupKey == FName(TEXT("P02_Combat_G9")); });
		const FDecision* FarAfter = DA.FindByPredicate([](const FDecision& D) { return D.GroupKey == FName(TEXT("P02_Combat_G8")); });
		const FDecision* NearAfter = DA.FindByPredicate([](const FDecision& D) { return D.GroupKey == FName(TEXT("P02_Combat_G9")); });
		auto SameMission = [](const FDecision* A, const FDecision* B)
		{
			return A && B && A->Role == B->Role && A->Side == B->Side
				&& FVector::Dist2D(A->Desired, B->Desired) <= 1.0f;
		};
		const bool bOk = NearBefore && FarBefore && FarAfter && NearAfter
			&& NearBefore->Role == ERole::Hold && FarBefore->Role == ERole::Flank
			&& SameMission(FarBefore, FarAfter) && SameMission(NearBefore, NearAfter);
		Expect(TEXT("swap_positions_follow_situation"), bOk,
			FString::Printf(TEXT("beforeNear=%s beforeFar=%s afterFarRole=%s afterNearRole=%s"),
				NearBefore ? RoleName(NearBefore->Role) : TEXT("none"), FarBefore ? RoleName(FarBefore->Role) : TEXT("none"),
				FarAfter ? RoleName(FarAfter->Role) : TEXT("none"), NearAfter ? RoleName(NearAfter->Role) : TEXT("none")));
	}

	// 4. Information loss / expiry: fresh intel -> flank; no contact or stale memory -> hold; timely memory still usable.
	{
		TArray<FSquadSituation> Squads;
		Squads.Add(StrongFar);
		TArray<FDecision> DVis;
		TArray<FDecision> DEmpty;
		TArray<FDecision> DStale;
		TArray<FDecision> DMemory;
		PlanAssignments(Squads, CtxVis, NoClaims, DVis);
		PlanAssignments(Squads, CtxEmpty, NoClaims, DEmpty);
		PlanAssignments(Squads, CtxStale, NoClaims, DStale);
		PlanAssignments(Squads, CtxMemory, NoClaims, DMemory);
		const bool bOk = DVis.Num() == 1 && DEmpty.Num() == 1 && DStale.Num() == 1 && DMemory.Num() == 1
			&& DVis[0].Role == ERole::Flank
			&& DEmpty[0].Role != ERole::Flank && DEmpty[0].Role != ERole::Support && DEmpty[0].Role == ERole::Hold
			&& DStale[0].Role == ERole::Hold && DStale[0].Role != ERole::Flank
			&& DMemory[0].Role == ERole::Flank && DMemory[0].Side == -1;
		Expect(TEXT("information_loss_and_expiry"), bOk,
			FString::Printf(TEXT("visible=%s empty=%s staleAge7=%s memoryAge2=%s"),
				DVis.Num() > 0 ? RoleName(DVis[0].Role) : TEXT("none"), DEmpty.Num() > 0 ? RoleName(DEmpty[0].Role) : TEXT("none"),
				DStale.Num() > 0 ? RoleName(DStale[0].Role) : TEXT("none"), DMemory.Num() > 0 ? RoleName(DMemory[0].Role) : TEXT("none")));
	}

	// 5. Inter-squad claim exclusion splits two similar strong squads onto opposite flank sides.
	{
		TArray<FSquadSituation> Squads;
		Squads.Add(MakeSquad(TEXT("A"), FVector(-4500.0, 0.0, 0.0), 3, 3, 0.0f, 100.0f));
		Squads.Add(MakeSquad(TEXT("B"), FVector(-4500.0, 100.0, 0.0), 3, 3, 0.0f, 100.0f));
		TArray<FDecision> Decisions;
		PlanAssignments(Squads, CtxVis, NoClaims, Decisions);
		const bool bOk = Decisions.Num() == 2 && Decisions[0].Role == ERole::Flank && Decisions[1].Role == ERole::Flank
			&& Decisions[0].Side != Decisions[1].Side && FVector::Dist2D(Decisions[0].Desired, Decisions[1].Desired) >= 1500.0f;
		Expect(TEXT("claim_exclusion_no_congestion"), bOk,
			FString::Printf(TEXT("sideA=%d sideB=%d destDist=%.0f"),
				Decisions.Num() > 0 ? Decisions[0].Side : 0, Decisions.Num() > 1 ? Decisions[1].Side : 0,
				Decisions.Num() > 1 ? FVector::Dist2D(Decisions[0].Desired, Decisions[1].Desired) : 0.0f));
	}

	// 6. Score debounce: dwell holds the old role, score margin holds, then a real deterioration switches to hold.
	{
		TArray<FCandidate> BaseCandidates;
		EvaluateCandidates(StrongFar, CtxVis, NoClaims, BaseCandidates);
		const FCandidate RecVis = PickBestCandidate(BaseCandidates);
		FDebounceMemory Memory;
		ERole OutRole = ERole::Standby;
		FVector OutDesired = FVector::ZeroVector;
		float OutScore = 0.0f;
		const FDebounceParams Params;
		const ESwitchResult R0 = ApplyDecisionDebounce(Memory, RecVis, RecVis.Score, 0.0f, Params, OutRole, OutDesired, OutScore);
		const bool bInitialFlank = R0 == ESwitchResult::Initial && OutRole == ERole::Flank;
		TArray<FCandidate> LostCandidates;
		EvaluateCandidates(StrongFar, CtxEmpty, NoClaims, LostCandidates);
		const FCandidate RecLost = PickBestCandidate(LostCandidates);
		const FCandidate* CurrentAfterLoss = FindMatchingCandidate(LostCandidates, ERole::Flank, OutDesired);
		const float FlankScoreNow = CurrentAfterLoss ? CurrentAfterLoss->Score : 0.0f;
		const ESwitchResult R1 = ApplyDecisionDebounce(Memory, RecLost, FlankScoreNow, 0.7f, Params, OutRole, OutDesired, OutScore);
		const bool bDwellHeld = R1 == ESwitchResult::KeepDebounce && OutRole == ERole::Flank;
		FDebounceParams StrictParams;
		StrictParams.SwitchMargin = 20.0f;
		const ESwitchResult R2 = ApplyDecisionDebounce(Memory, RecLost, FlankScoreNow, 2.0f, StrictParams, OutRole, OutDesired, OutScore);
		const bool bMarginHeld = R2 == ESwitchResult::KeepDebounce && OutRole == ERole::Flank;
		const ESwitchResult R3 = ApplyDecisionDebounce(Memory, RecLost, FlankScoreNow, 2.0f, Params, OutRole, OutDesired, OutScore);
		const bool bSwitched = R3 == ESwitchResult::Switch && OutRole == ERole::Hold;
		Expect(TEXT("score_debounce_and_reassign"), bInitialFlank && bDwellHeld && bMarginHeld && bSwitched,
			FString::Printf(TEXT("initial=%s dwell=%s margin=%s switch=%s lostBest=%s(%0.1f) flankNow=%.1f"),
				SwitchResultName(R0), SwitchResultName(R1), SwitchResultName(R2), SwitchResultName(R3),
				RoleName(RecLost.Role), RecLost.Score, FlankScoreNow));
	}

	// 7. Failure avoidance: real NoPath cooldown excludes the failed neighborhood, expires, stays bounded, and releases/standbys after a bounded run.
	{
		TArray<FP9SquadFailureRecord> Records;
		const FVector FailedDest(-1053.0, -2170.0, 0.0);
		AddFailureRecord(Records, FailedDest, 10.0f);
		const bool bNearExcluded = IsFailureExcluded(Records, FailedDest);
		const bool bNeighborExcluded = IsFailureExcluded(Records, FailedDest + FVector(400.0, 0.0, 0.0));
		const bool bNextRingOpen = !IsFailureExcluded(Records, FailedDest + FVector(840.0, 0.0, 0.0));
		for (int32 Index = 1; Index <= 10; ++Index)
		{
			AddFailureRecord(Records, FVector(-1053.0 + Index * 2000.0, -2170.0, 0.0), 10.0f);
		}
		const bool bBounded = Records.Num() <= MaxFailureRecords;
		PruneFailureRecords(Records, 10.0f + FailureCooldownSeconds + 0.5f);
		const bool bExpiredOpen = Records.Num() == 0;
		const FFailureDecision F1 = PlanFailureResponse(1);
		const FFailureDecision F2 = PlanFailureResponse(MaxConsecutiveFailures - 1);
		const FFailureDecision F3 = PlanFailureResponse(MaxConsecutiveFailures);
		const bool bBoundedFailures = F1.bReleaseClaim && !F1.bStandby && F1.bRouteInvalid
			&& FMath::IsNearlyEqual(F1.BackoffSeconds, RetryBackoffSeconds, 0.01f)
			&& F2.bReleaseClaim && !F2.bStandby
			&& F3.bReleaseClaim && F3.bStandby && F3.BackoffSeconds > F2.BackoffSeconds;
		Expect(TEXT("failure_cooldown_and_bounded_standby"), bNearExcluded && bNeighborExcluded && bNextRingOpen && bBounded && bExpiredOpen && bBoundedFailures,
			FString::Printf(TEXT("near=%d neighbor=%d ring3Open=%d recordsBounded=%d expiredOpen=%d f1=(release=%d standby=%d backoff=%.1f) f3=(release=%d standby=%d backoff=%.1f)"),
				bNearExcluded ? 1 : 0, bNeighborExcluded ? 1 : 0, bNextRingOpen ? 1 : 0, bBounded ? 1 : 0, bExpiredOpen ? 1 : 0,
				F1.bReleaseClaim ? 1 : 0, F1.bStandby ? 1 : 0, F1.BackoffSeconds, F3.bReleaseClaim ? 1 : 0, F3.bStandby ? 1 : 0, F3.BackoffSeconds));
	}

	// 8. Same-role side switch debounce: marginal gain holds the old side, significant gain or failed route switches.
	{
		const FDebounceParams Params;
		FCandidate SideA;
		SideA.Role = ERole::Flank; SideA.Side = -1; SideA.Score = 50.0f; SideA.Desired = FVector(0.0, -1000.0, 0.0);
		FCandidate SideB;
		SideB.Role = ERole::Flank; SideB.Side = 1; SideB.Score = 50.0f; SideB.Desired = FVector(0.0, 1000.0, 0.0);
		FDebounceMemory Mem;
		ERole OutRole = ERole::Standby;
		FVector OutDesired = FVector::ZeroVector;
		float OutScore = 0.0f;
		ApplyDecisionDebounce(Mem, SideA, SideA.Score, 0.0f, Params, OutRole, OutDesired, OutScore);
		FCandidate SmallGain = SideB;
		SmallGain.Score = SideA.Score + SideSwitchScoreMargin - 2.0f;
		const ESwitchResult RSmall = ApplyDecisionDebounce(Mem, SmallGain, SideA.Score, 2.0f, Params, OutRole, OutDesired, OutScore);
		const bool bSmallHeld = RSmall == ESwitchResult::KeepDebounce && OutRole == ERole::Flank
			&& FVector::Dist2D(OutDesired, SideA.Desired) <= 1.0f;
		FCandidate BigGain = SideB;
		BigGain.Score = SideA.Score + SideSwitchScoreMargin + 2.0f;
		const ESwitchResult RBig = ApplyDecisionDebounce(Mem, BigGain, SideA.Score, 2.5f, Params, OutRole, OutDesired, OutScore);
		const bool bBigSwitched = RBig == ESwitchResult::Switch && OutRole == ERole::Flank
			&& FVector::Dist2D(OutDesired, SideB.Desired) <= 1.0f;
		FDebounceMemory MemInvalid;
		ApplyDecisionDebounce(MemInvalid, SideA, SideA.Score, 0.0f, Params, OutRole, OutDesired, OutScore);
		MemInvalid.bCurrentRouteInvalid = true;
		FCandidate LowerGain = SideB;
		LowerGain.Score = SideA.Score - 5.0f;
		const ESwitchResult RInvalid = ApplyDecisionDebounce(MemInvalid, LowerGain, SideA.Score, 2.0f, Params, OutRole, OutDesired, OutScore);
		const bool bInvalidSwitched = RInvalid == ESwitchResult::Switch && OutRole == ERole::Flank
			&& FVector::Dist2D(OutDesired, SideB.Desired) <= 1.0f;
		Expect(TEXT("side_switch_needs_margin_or_invalid_route"), bSmallHeld && bBigSwitched && bInvalidSwitched,
			FString::Printf(TEXT("smallGain=%s bigGain=%s routeInvalid=%s"), SwitchResultName(RSmall), SwitchResultName(RBig), SwitchResultName(RInvalid)));
	}

	// 9. Arrival assertion helper: intermediate waypoint, far centroid and non-arrived result are never mission arrival.
	{
		const bool bWaypointFalse = !IsMissionArrival(true, FVector(0.0, 0.0, 0.0), FVector(0.0, 0.0, 0.0), 350.0f, true);
		const bool bFarFalse = !IsMissionArrival(true, FVector(0.0, 0.0, 0.0), FVector(400.0, 0.0, 0.0), 350.0f, false);
		const bool bNearTrue = IsMissionArrival(true, FVector(0.0, 0.0, 0.0), FVector(200.0, 0.0, 0.0), 350.0f, false);
		const bool bResultFalse = !IsMissionArrival(false, FVector(0.0, 0.0, 0.0), FVector(0.0, 0.0, 0.0), 350.0f, false);
		Expect(TEXT("arrival_requires_real_position_and_mission"), bWaypointFalse && bFarFalse && bNearTrue && bResultFalse,
			FString::Printf(TEXT("waypointFaithful=%d farRejected=%d nearAccepted=%d resultRejected=%d"),
				bWaypointFalse ? 1 : 0, bFarFalse ? 1 : 0, bNearTrue ? 1 : 0, bResultFalse ? 1 : 0));
	}

	const bool bAll = Passed == Total;
	UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP9TacticsProbe] %s %d/%d checks (pure autonomous decision core shared with live dispatch; live match untouched)"),
		bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
		bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSP9TacticsProbe")));
	if (!bAll)
	{
		UE_LOG(LogTemp, Error, TEXT("[RTSP9TacticsProbe] FAIL %d/%d checks"), Passed, Total);
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSP9TacticsProbeCommand(
	TEXT("RTS.P9TacticsProbe"),
	TEXT("Read-only P9 autonomous tactics probe: pure decision/claim/debounce checks shared with live dispatch"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSP9TacticsProbeCommand));
#endif
