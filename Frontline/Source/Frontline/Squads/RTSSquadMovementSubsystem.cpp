#include "RTSSquadMovementSubsystem.h"

#include "../Selection/RTSSelectable.h"
#include "../Selection/RTSSelectionMember.h"
#include "../Combat/RTSCombatSimulation.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopeExit.h"
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
#include "Kismet/KismetSystemLibrary.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogRTSSquadMovement, Log, All);

#include "RTSNavLab.inl"

namespace
{
	using EResult = ERTSSquadOrderResult;
	constexpr double ArrivalDistance = 18.0;
	constexpr double BodySeparation = FRTSFormationPlanner::Radius * 2.0;
	// Dynamic steering keeps the hard 260 cm body clearance; yield/back-off resolves conflicts without packing.
	constexpr double SteeringSeparation = BodySeparation;
	constexpr float StallSeconds = 4.0f;
	constexpr float MaxSimulationStep = 0.05f;
	// Standby proactive yield: bounded lateral clearance, smooth steps, release hysteresis.
	constexpr float StandbyYieldSpeed = 290.0f;
	constexpr float StandbyReturnSpeed = 280.0f;
	constexpr double StandbyTriggerLateral = BodySeparation + 80.0; // 340 cm predicted corridor half-width
	constexpr double StandbyClearLateral = BodySeparation + 40.0;   // 300 cm lateral clearance target
	constexpr double StandbyMaxTravel = 340.0;
	constexpr float StandbyReleaseDelay = 0.45f;
	constexpr float StandbyReturnCooldown = 0.35f;

	// ---- Runtime turn-rate control (RTS.Turn.*) ----
	static TAutoConsoleVariable<float> CVarRTSTurnInfantry(
		TEXT("RTS.Turn.Infantry"),
		360.0f,
		TEXT("Squad infantry (normal and anti-armor) max turn rate in degrees/second. Positive finite value, clamped 5..1440. Default 360."),
		ECVF_Cheat);
	static TAutoConsoleVariable<float> CVarRTSTurnVehicle(
		TEXT("RTS.Turn.Vehicle"),
		90.0f,
		TEXT("Squad vehicle hull max turn rate in degrees/second; hull turns in place before driving. Positive finite value, clamped 5..720. Default 90."),
		ECVF_Cheat);
	static TAutoConsoleVariable<int32> CVarRTSTurnDebug(
		TEXT("RTS.Turn.Debug"),
		0,
		TEXT("Log [RTSTurn] turning start/end yaw, duration, rate, max step, drift/progress and over-budget. 0=off (default), 1=on."),
		ECVF_Cheat);

	constexpr float MinTurnRateDeg = 5.0f;
	constexpr float MaxInfantryTurnRateDeg = 1440.0f;
	constexpr float MaxVehicleTurnRateDeg = 720.0f;
	// Finite vehicle turn-time credit: one 180-degree equivalent per no-translation phase.
	constexpr float VehicleTurnCreditDeg = 180.0f;
	constexpr float VehicleTurnCreditResetDistance = 50.0f;

	float GetInfantryTurnRateDeg()
	{
		const float Value = CVarRTSTurnInfantry.GetValueOnGameThread();
		return FMath::IsFinite(Value) ? FMath::Clamp(Value, MinTurnRateDeg, MaxInfantryTurnRateDeg) : 360.0f;
	}

	float GetVehicleTurnRateDeg()
	{
		const float Value = CVarRTSTurnVehicle.GetValueOnGameThread();
		return FMath::IsFinite(Value) ? FMath::Clamp(Value, MinTurnRateDeg, MaxVehicleTurnRateDeg) : 90.0f;
	}

	bool IsRTSTurnDebugEnabled()
	{
		return CVarRTSTurnDebug.GetValueOnGameThread() != 0;
	}

	TMap<TWeakObjectPtr<const AActor>, double> GRTSTurnLogLast;

	void ResetRTSTurnDebugLog()
	{
		GRTSTurnLogLast.Reset();
	}

	bool RTSTurnLogAllowed(const AActor* Actor, double Interval = 0.1)
	{
		if (!Actor)
		{
			return false;
		}
		if (GRTSTurnLogLast.Num() > 512)
		{
			GRTSTurnLogLast.Reset();
		}
		const double Now = FPlatformTime::Seconds();
		double& Last = GRTSTurnLogLast.FindOrAdd(TWeakObjectPtr<const AActor>(Actor));
		if (Last > 0.0 && Now - Last < Interval)
		{
			return false;
		}
		Last = Now;
		return true;
	}

	// Shortest-arc yaw step limited to Rate * DeltaSeconds; +-180 ties always turn the same way.
	float LimitTurnYaw(float CurrentYaw, float DesiredYaw, float MaxRateDeg, float DeltaSeconds, float& OutAppliedDelta)
	{
		float Delta = FMath::FindDeltaAngleDegrees(CurrentYaw, DesiredYaw);
		if (FMath::Abs(FMath::Abs(Delta) - 180.0f) < 1e-3f)
		{
			Delta = 180.0f;
		}
		const float MaxStep = FMath::Max(0.0f, MaxRateDeg) * FMath::Max(0.0f, DeltaSeconds);
		const float Applied = FMath::Clamp(Delta, -MaxStep, MaxStep);
		OutAppliedDelta = Applied;
		return FMath::UnwindDegrees(CurrentYaw + Applied);
	}

	template <typename TMember>
	void TurnTelemetryBegin(TMember& Member, const AActor* Actor, const FName& GroupKey, const FName& MemberKey, float CurrentYaw, float TargetYaw, const FVector& Pos, float RateDeg)
	{
		Member.bTurnActive = true;
		Member.TurnStartYaw = CurrentYaw;
		Member.TurnTargetYaw = TargetYaw;
		Member.TurnLastYaw = CurrentYaw;
		Member.TurnRateDeg = RateDeg;
		Member.TurnDuration = 0.0f;
		Member.TurnMaxStepDeg = 0.0f;
		Member.TurnOverBudgetDeg = 0.0f;
		Member.TurnMaxDrift = 0.0f;
		Member.TurnStartPos = Pos;
		Member.TurnLastPos = Pos;
		Member.TurnGroupKey = GroupKey;
		Member.TurnMemberKey = MemberKey;
		if (IsRTSTurnDebugEnabled() && RTSTurnLogAllowed(Actor, 0.1))
		{
			const float Angle = FMath::Abs(FMath::FindDeltaAngleDegrees(CurrentYaw, TargetYaw));
			UE_LOG(LogRTSSquadMovement, Warning, TEXT("[RTSTurn] begin group=%s member=%s actor=%s startYaw=%.2f targetYaw=%.2f angle=%.2f rate=%.1f"),
				*GroupKey.ToString(), *MemberKey.ToString(), Actor ? *Actor->GetName() : TEXT("-"), CurrentYaw, TargetYaw, Angle, RateDeg);
		}
	}

	template <typename TMember>
	void TurnTelemetryRecord(TMember& Member, float TargetYaw, float NewYaw, const FVector& NewPos, float StepSeconds, float RateDeg, float AppliedDeltaDeg)
	{
		if (!Member.bTurnActive)
		{
			return;
		}
		Member.TurnTargetYaw = TargetYaw;
		Member.TurnLastYaw = NewYaw;
		Member.TurnLastPos = NewPos;
		Member.TurnRateDeg = RateDeg;
		const float AbsApplied = FMath::Abs(AppliedDeltaDeg);
		if (RateDeg > 1e-3f)
		{
			Member.TurnDuration += AbsApplied / RateDeg;
		}
		Member.TurnMaxStepDeg = FMath::Max(Member.TurnMaxStepDeg, AbsApplied);
		const float Budget = RateDeg * FMath::Max(0.0f, StepSeconds);
		if (AbsApplied > Budget + 1e-3f)
		{
			Member.TurnOverBudgetDeg = FMath::Max(Member.TurnOverBudgetDeg, AbsApplied - Budget);
		}
		Member.TurnMaxDrift = FMath::Max(Member.TurnMaxDrift, static_cast<float>(FVector::Dist2D(Member.TurnStartPos, NewPos)));
	}

	template <typename TMember>
	void TurnTelemetryEnd(TMember& Member, const AActor* Actor, const TCHAR* Reason)
	{
		if (!Member.bTurnActive)
		{
			return;
		}
		if (IsRTSTurnDebugEnabled() && RTSTurnLogAllowed(Actor, 0.1))
		{
			const float Progress = static_cast<float>(FVector::Dist2D(Member.TurnStartPos, Member.TurnLastPos));
			const float Angle = FMath::Abs(FMath::FindDeltaAngleDegrees(Member.TurnStartYaw, Member.TurnTargetYaw));
			const float Turned = FMath::Abs(FMath::FindDeltaAngleDegrees(Member.TurnStartYaw, Member.TurnLastYaw));
			UE_LOG(LogRTSSquadMovement, Warning, TEXT("[RTSTurn] end group=%s member=%s actor=%s reason=%s startYaw=%.2f endYaw=%.2f targetYaw=%.2f angle=%.2f turned=%.2f dur=%.3fs rate=%.1f maxStep=%.2f drift=%.1f progress=%.1f over=%.2f"),
				*Member.TurnGroupKey.ToString(), *Member.TurnMemberKey.ToString(), Actor ? *Actor->GetName() : TEXT("-"), Reason,
				Member.TurnStartYaw, Member.TurnLastYaw, Member.TurnTargetYaw, Angle, Turned, Member.TurnDuration, Member.TurnRateDeg,
				Member.TurnMaxStepDeg, Member.TurnMaxDrift, Progress, Member.TurnOverBudgetDeg);
		}
		Member.bTurnActive = false;
		Member.TurnStartYaw = 0.0f;
		Member.TurnTargetYaw = 0.0f;
		Member.TurnLastYaw = 0.0f;
		Member.TurnRateDeg = 0.0f;
		Member.TurnDuration = 0.0f;
		Member.TurnMaxStepDeg = 0.0f;
		Member.TurnOverBudgetDeg = 0.0f;
		Member.TurnMaxDrift = 0.0f;
		Member.TurnStartPos = FVector::ZeroVector;
		Member.TurnLastPos = FVector::ZeroVector;
		Member.TurnGroupKey = NAME_None;
		Member.TurnMemberKey = NAME_None;
	}

	// Infantry move helper: rotation only changes when the displacement is actually adopted by the actor.
	template <typename TMember>
	bool ApplyInfantryMoveWithTurn(AActor* Actor, TMember& Member, const FName& GroupKey, const FName& MemberKey,
		const FVector& From, const FVector& Next, const FVector& Direction, float DeltaSeconds, bool& bOutTurned)
	{
		bOutTurned = false;
		const FRotator CurrentRot = Actor->GetActorRotation();
		const FRotator TargetRot = Direction.Rotation();
		const float CurrentYaw = CurrentRot.Yaw;
		const float TargetYaw = TargetRot.Yaw;
		const float Rate = GetInfantryTurnRateDeg();
		float Applied = 0.0f;
		const float NewYaw = LimitTurnYaw(CurrentYaw, TargetYaw, Rate, DeltaSeconds, Applied);
		const bool bAdopted = Actor->SetActorLocationAndRotation(Next, FRotator(TargetRot.Pitch, NewYaw, TargetRot.Roll), true);
		if (bAdopted)
		{
			const bool bDisplaced = FVector::DistSquared(Actor->GetActorLocation(), From) > 1e-4;
			if (bDisplaced)
			{
				Member.PendingFaceYaw = TargetYaw;
				Member.bPendingFace = FMath::Abs(FMath::FindDeltaAngleDegrees(NewYaw, TargetYaw)) > 0.1f;
			}
		}
		if (bAdopted && FMath::Abs(Applied) > 1e-4f)
		{
			if (!Member.bTurnActive)
			{
				TurnTelemetryBegin(Member, Actor, GroupKey, MemberKey, CurrentYaw, TargetYaw, From, Rate);
			}
			TurnTelemetryRecord(Member, TargetYaw, NewYaw, Next, DeltaSeconds, Rate, Applied);
			bOutTurned = true;
		}
		return bAdopted;
	}

	// Stationary substep continuation of the last actually adopted infantry move heading.
	template <typename TMember>
	bool AdvancePendingFacing(TMember& Member, AActor* Actor, const FName& GroupKey, const FName& MemberKey, float DeltaSeconds)
	{
		if (!Actor || !Member.bPendingFace || DeltaSeconds <= 0.0f)
		{
			return false;
		}
		const FRotator CurrentRot = Actor->GetActorRotation();
		const float CurrentYaw = CurrentRot.Yaw;
		if (FMath::Abs(FMath::FindDeltaAngleDegrees(CurrentYaw, Member.PendingFaceYaw)) <= 0.1f)
		{
			Member.bPendingFace = false;
			if (Member.bTurnActive)
			{
				TurnTelemetryEnd(Member, Actor, TEXT("aligned"));
			}
			return false;
		}
		const float Rate = GetInfantryTurnRateDeg();
		float Applied = 0.0f;
		const float NewYaw = LimitTurnYaw(CurrentYaw, Member.PendingFaceYaw, Rate, DeltaSeconds, Applied);
		if (FMath::Abs(Applied) <= 1e-4f)
		{
			return false;
		}
		const FVector Pos = Actor->GetActorLocation();
		if (!Actor->SetActorLocationAndRotation(Pos, FRotator(CurrentRot.Pitch, NewYaw, CurrentRot.Roll), true))
		{
			return false;
		}
		if (!Member.bTurnActive)
		{
			TurnTelemetryBegin(Member, Actor, GroupKey, MemberKey, CurrentYaw, Member.PendingFaceYaw, Pos, Rate);
		}
		TurnTelemetryRecord(Member, Member.PendingFaceYaw, NewYaw, Pos, DeltaSeconds, Rate, Applied);
		if (FMath::Abs(FMath::FindDeltaAngleDegrees(NewYaw, Member.PendingFaceYaw)) <= 0.1f)
		{
			Member.bPendingFace = false;
			TurnTelemetryEnd(Member, Actor, TEXT("aligned"));
		}
		return true;
	}

	bool IsMovingOrderType(ERTSSquadOrderType Type)
	{
		return Type == ERTSSquadOrderType::Move || Type == ERTSSquadOrderType::Attack
			|| Type == ERTSSquadOrderType::AttackMove || Type == ERTSSquadOrderType::Retreat
			|| Type == ERTSSquadOrderType::EnterBuilding;
	}

	// Only active while a compact formation is clearing a shared exit. The caller's
	// destination never changes; a shoulder is a waypoint, not a successful order.
	struct FExitLane
	{
		FVector Axis;
		FVector Home;
		TArray<uint64, TInlineAllocator<3>> FollowingOrders;
		FVector Turn = FVector::ZeroVector;
		FVector MergePoint = FVector::ZeroVector;
		FName Group;
		int32 MergeOrder = 0;
		bool bMerge = false;
	};
	constexpr double MergeGateDistance = 310.0;
	constexpr double MergeRowTolerance = 80.0;
	TMap<TWeakObjectPtr<AActor>, FExitLane> ExitLanes;

	struct FMemberMotionProgress
	{
		FVector Anchor = FVector::ZeroVector;
		float StillSeconds = 0.0f;
		float RepathHold = 0.0f;
		bool bInit = false;
	};
	TMap<TWeakObjectPtr<AActor>, FMemberMotionProgress> MemberMotionProgress;
	TMap<TWeakObjectPtr<URTSSquadMovementSubsystem>, float> GlobalSquadSpeedScales;
	TSet<const URTSSquadMovementSubsystem*> TerminalLockedSubsystems;

	float NormalizeSquadSpeedScale(float Scale)
	{
		return FMath::IsFinite(Scale) ? FMath::Clamp(Scale, 0.05f, 10.0f) : 1.0f;
	}

	float GetGlobalSquadSpeedScale(const URTSSquadMovementSubsystem* System)
	{
		const float* Found = GlobalSquadSpeedScales.Find(const_cast<URTSSquadMovementSubsystem*>(System));
		return Found ? *Found : 1.0f;
	}

	template <typename T>
	TArray<FName> SortedKeys(const TMap<FName, T>& Map)
	{
		TArray<FName> Keys;
		Map.GenerateKeyArray(Keys);
		Keys.Sort(FNameLexicalLess());
		return Keys;
	}

	bool IsLiveCombatMember(const AActor* Actor)
	{
		const ARTSSelectionMember* Member = Cast<ARTSSelectionMember>(Actor);
		return Member && Member->IsCombatMember() && Member->IsCombatAlive();
	}

	template <typename TGroup>
	bool IsEnemyCombatGroup(const TGroup& Group)
	{
		for (const auto& Pair : Group.Members)
		{
			if (const ARTSSelectionMember* Member = Cast<ARTSSelectionMember>(Pair.Value.Actor.Get()))
			{
				if (Member->IsCombatMember() && Member->GetCombatFaction() == ERTSCombatFaction::Enemy)
				{
					return true;
				}
			}
		}
		return false;
	}

	// Resolves an Attack target without ever using a fog-hidden unit's live coordinates.
	// Hidden opposing targets report TargetLost; missing/own/dead targets stay InvalidTarget.
	bool ResolveAttackTargetChecked(UWorld* World, FName Key, FName TargetUnitKey, FVector& OutDestination, ERTSSquadOrderResult& OutFailure)
	{
		OutFailure = ERTSSquadOrderResult::InvalidTarget;
		if (!World || TargetUnitKey.IsNone())
		{
			return false;
		}
		const URTSCombatSimulation* Combat = World->GetSubsystem<URTSCombatSimulation>();
		if (!Combat)
		{
			return false;
		}
		ERTSCombatFaction GroupFaction = ERTSCombatFaction::Friendly;
		if (!Combat->GetGroupFaction(Key, GroupFaction))
		{
			return false;
		}
		ERTSCombatFaction UnitFaction = ERTSCombatFaction::Friendly;
		FName UnitGroup = NAME_None;
		bool bAlive = false;
		FVector Location = FVector::ZeroVector;
		if (!Combat->GetUnitInfo(TargetUnitKey, UnitFaction, UnitGroup, bAlive, Location))
		{
			return false;
		}
		if (!bAlive || UnitFaction == GroupFaction)
		{
			return false;
		}
		if (Combat->IsFogOfWarActive() && !Combat->VisibleTo(GroupFaction, TargetUnitKey))
		{
			OutFailure = ERTSSquadOrderResult::TargetLost;
			return false;
		}
		FVector Ground = FVector::ZeroVector;
		if (Location.ContainsNaN() || !FRTSFormationPlanner::ProjectGround(*World, Location, 120.0, Ground))
		{
			return false;
		}
		OutDestination = Ground;
		OutFailure = ERTSSquadOrderResult::Accepted;
		return true;
	}

	// ---- P8 native vehicle priority / infantry yield (only active while an armored vehicle exists) ----
	// Hull half extents follow ARTSVehicleLabVehicle (196 x 147). 245 is the exact half-diagonal
	// (sqrt(196^2 + 147^2)), so every rotated hull corner stays inside the static sweep circle.
	constexpr double P8HullHalfLength = 196.0;
	constexpr double P8HullHalfWidth = 147.0;
	constexpr double P8VehicleBoundingRadius = 245.0;
	constexpr double P8VehicleDoorGuardMargin = 10.0;
	constexpr double P8InfantryHullMargin = 10.0;
	constexpr double P8InfantryHullClearance = FRTSFormationPlanner::Radius + P8InfantryHullMargin;
	constexpr double P8VehicleArrivalRadius = 24.0;
	constexpr double P8VehicleSlotSeparation = P8VehicleBoundingRadius * 2.0 + 20.0;
	constexpr double P8VehicleVsInfantrySeparation = P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 10.0;

	struct FP8VehicleHull
	{
		TWeakObjectPtr<AActor> Actor;
		FVector Center = FVector::ZeroVector;
		float YawDeg = 0.0f;
	};
	using FP8HullList = TArray<FP8VehicleHull, TInlineAllocator<4>>;

	struct FP8RestrictedZone
	{
		bool bActive = false;
		FVector Center = FVector::ZeroVector;
		double HalfX = 0.0;
		double HalfY = 0.0;
	};

	struct FP8MoveLogState
	{
		TWeakObjectPtr<UWorld> World;
		bool bSummaryLogged = false;
		TMap<TWeakObjectPtr<AActor>, double> LastLogTime;
		TMap<TWeakObjectPtr<AActor>, uint64> LastPlanSequence;
	};
	FP8MoveLogState GP8MoveLog;

	void P8MoveLog(UWorld* World, const FString& Line)
	{
		if (!World)
		{
			return;
		}
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
		UKismetSystemLibrary::PrintString(World, Line, false, true);
#endif
		UE_LOG(LogRTSSquadMovement, Warning, TEXT("%s"), *Line);
	}

	bool P8MoveLogAllowed(UWorld* World, const AActor* Actor, double Interval)
	{
		if (!World || !Actor)
		{
			return false;
		}
		if (GP8MoveLog.World.Get() != World)
		{
			GP8MoveLog = FP8MoveLogState{};
			GP8MoveLog.World = World;
		}
		const double Now = FPlatformTime::Seconds();
		const TWeakObjectPtr<AActor> ActorKey(const_cast<AActor*>(Actor));
		double& Last = GP8MoveLog.LastLogTime.FindOrAdd(ActorKey);
		if (Last > 0.0 && Now - Last < Interval)
		{
			return false;
		}
		Last = Now;
		return true;
	}

	bool IsArmoredVehicleActor(const AActor* Actor)
	{
		const ARTSSelectionMember* Member = Cast<ARTSSelectionMember>(Actor);
		return Member && Member->IsArmoredVehicle();
	}

	template <typename TGroup>
	bool P8GroupIsVehicleOnly(const TGroup& Group)
	{
		bool bAny = false;
		for (const auto& Pair : Group.Members)
		{
			const AActor* Actor = Pair.Value.Actor.Get();
			if (!Actor)
			{
				continue;
			}
			if (!IsArmoredVehicleActor(Actor))
			{
				return false;
			}
			bAny = true;
		}
		return bAny;
	}

	template <typename TSquadMap>
	void P8CollectVehicleHulls(const TSquadMap& Squads, FP8HullList& OutHulls)
	{
		OutHulls.Reset();
		for (const auto& GroupPair : Squads)
		{
			for (const auto& MemberPair : GroupPair.Value.Members)
			{
				AActor* Actor = MemberPair.Value.Actor.Get();
				const ARTSSelectionMember* Member = Cast<ARTSSelectionMember>(Actor);
				if (Actor && Member && Member->IsArmoredVehicle() && !Actor->IsActorBeingDestroyed())
				{
					FP8VehicleHull& Hull = OutHulls.AddDefaulted_GetRef();
					Hull.Actor = Actor;
					Hull.Center = Actor->GetActorLocation();
					Hull.YawDeg = Member->GetHullYawWorld();
				}
			}
		}
	}

	double P8PointSignedDistanceToRect2D(const FVector& Point, const FVector& Center, double YawDeg, double HalfLength, double HalfWidth)
	{
		const FVector2D Local = FVector2D(Point.X - Center.X, Point.Y - Center.Y).GetRotated(-YawDeg);
		const double QX = FMath::Abs(Local.X) - HalfLength;
		const double QY = FMath::Abs(Local.Y) - HalfWidth;
		const double OutX = FMath::Max(QX, 0.0);
		const double OutY = FMath::Max(QY, 0.0);
		return FMath::Sqrt(OutX * OutX + OutY * OutY) + FMath::Min(FMath::Max(QX, QY), 0.0);
	}

	double P8SegmentRectDistSq2D(const FVector& A, const FVector& B, const FVector& Center, double YawDeg, double HalfLength, double HalfWidth)
	{
		const double YawRad = FMath::DegreesToRadians(YawDeg);
		const double C = FMath::Cos(YawRad);
		const double S = FMath::Sin(YawRad);
		const auto ToLocal = [&](const FVector& P) -> FVector2D
		{
			const double DX = P.X - Center.X;
			const double DY = P.Y - Center.Y;
			return FVector2D(DX * C + DY * S, -DX * S + DY * C);
		};
		const FVector2D LA = ToLocal(A);
		const FVector2D LB = ToLocal(B);
		const FVector2D D = LB - LA;
		const double Origin[2] = {LA.X, LA.Y};
		const double Delta[2] = {D.X, D.Y};
		const double Extent[2] = {HalfLength, HalfWidth};
		double TMin = 0.0, TMax = 1.0;
		bool bIntersects = true;
		for (int32 Axis = 0; Axis < 2 && bIntersects; ++Axis)
		{
			if (FMath::Abs(Delta[Axis]) < 1e-12)
			{
				if (Origin[Axis] < -Extent[Axis] || Origin[Axis] > Extent[Axis])
				{
					bIntersects = false;
				}
			}
			else
			{
				double T1 = (-Extent[Axis] - Origin[Axis]) / Delta[Axis];
				double T2 = (Extent[Axis] - Origin[Axis]) / Delta[Axis];
				if (T1 > T2)
				{
					Swap(T1, T2);
				}
				TMin = FMath::Max(TMin, T1);
				TMax = FMath::Min(TMax, T2);
				if (TMin > TMax)
				{
					bIntersects = false;
				}
			}
		}
		if (bIntersects)
		{
			return 0.0;
		}
		const auto PointRectDistSq = [&](const FVector2D& P) -> double
		{
			const double CX = FMath::Clamp(P.X, -HalfLength, HalfLength);
			const double CY = FMath::Clamp(P.Y, -HalfWidth, HalfWidth);
			const double DX = P.X - CX;
			const double DY = P.Y - CY;
			return DX * DX + DY * DY;
		};
		const auto PointSegDistSq = [](const FVector2D& P, const FVector2D& S0, const FVector2D& S1) -> double
		{
			const FVector2D AB = S1 - S0;
			const double LenSq = AB.SizeSquared();
			const double T = LenSq > 1e-12 ? FMath::Clamp(FVector2D::DotProduct(P - S0, AB) / LenSq, 0.0, 1.0) : 0.0;
			return FVector2D::DistSquared(P, S0 + AB * T);
		};
		double Best = FMath::Min(PointRectDistSq(LA), PointRectDistSq(LB));
		const FVector2D Corners[4] = {FVector2D(HalfLength, HalfWidth), FVector2D(-HalfLength, HalfWidth), FVector2D(-HalfLength, -HalfWidth), FVector2D(HalfLength, -HalfWidth)};
		for (const FVector2D& Corner : Corners)
		{
			Best = FMath::Min(Best, PointSegDistSq(Corner, LA, LB));
		}
		return Best;
	}

	double P8SegmentHullDistSq2D(const FVector& A, const FVector& B, const FP8VehicleHull& Hull)
	{
		return P8SegmentRectDistSq2D(A, B, Hull.Center, Hull.YawDeg, P8HullHalfLength, P8HullHalfWidth);
	}

	FP8RestrictedZone P8MakeOutpostRestrictedZone(const UWorld* World)
	{
		FP8RestrictedZone Zone;
		const URTSCombatSimulation* Combat = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (Combat && Combat->IsCampaignOutpostDoorActive())
		{
			const FRTSGarrisonSnapshot Snapshot = Combat->GetGarrisonSnapshot();
			const double Inflate = P8VehicleBoundingRadius + P8VehicleDoorGuardMargin;
			Zone.bActive = true;
			Zone.Center = FVector(Snapshot.Center.X, Snapshot.Center.Y, 0.0);
			Zone.HalfX = static_cast<double>(Snapshot.HalfWidth) + Inflate;
			Zone.HalfY = static_cast<double>(Snapshot.HalfHeight) + Inflate;
		}
		return Zone;
	}

	bool P8PointInRestrictedZone(const FVector& Point, const FP8RestrictedZone& Zone)
	{
		return Zone.bActive && FMath::Abs(Point.X - Zone.Center.X) <= Zone.HalfX && FMath::Abs(Point.Y - Zone.Center.Y) <= Zone.HalfY;
	}

	double P8SegmentZoneDistSq2D(const FVector& A, const FVector& B, const FP8RestrictedZone& Zone)
	{
		if (!Zone.bActive)
		{
			return TNumericLimits<double>::Max();
		}
		return P8SegmentRectDistSq2D(A, B, Zone.Center, 0.0, Zone.HalfX, Zone.HalfY);
	}

	// Infantry planner query: original 130 cm defaults plus every vehicle hull (196 x 147 at current
	// hull yaw) as a dynamic obstacle; ActualRadius already includes the planner margin.
	FRTSFormationQuery P8MakeInfantryVehicleQuery(const FP8HullList& Hulls)
	{
		FRTSFormationQuery Query;
		Query.DynamicObstacleTest = [Hulls](const FVector& From, const FVector& To, double ActualRadius) -> bool
		{
			const double RadiusSq = ActualRadius * ActualRadius;
			for (const FP8VehicleHull& Hull : Hulls)
			{
				if (P8SegmentHullDistSq2D(From, To, Hull) < RadiusSq - 1e-6)
				{
					return true;
				}
			}
			return false;
		};
		return Query;
	}

	// Vehicle planner query: 245 cm conservative corner circle for static sweeps, other vehicles'
	// hulls as dynamic obstacles and the B outpost/door footprint (inflated) as a hard no-drive zone.
	FRTSFormationQuery P8MakeVehiclePlannerQuery(const AActor* Self, const FP8HullList& Hulls, const FP8RestrictedZone& Zone)
	{
		FRTSFormationQuery Query;
		Query.Radius = P8VehicleBoundingRadius;
		Query.DynamicObstacleTest = [Self, Hulls, Zone](const FVector& From, const FVector& To, double ActualRadius) -> bool
		{
			if (Zone.bActive && P8SegmentZoneDistSq2D(From, To, Zone) <= 0.0)
			{
				return true;
			}
			const double RadiusSq = ActualRadius * ActualRadius;
			for (const FP8VehicleHull& Hull : Hulls)
			{
				if (Hull.Actor.Get() == Self)
				{
					continue;
				}
				if (P8SegmentHullDistSq2D(From, To, Hull) < RadiusSq - 1e-6)
				{
					return true;
				}
			}
			return false;
		};
		return Query;
	}

	bool P8HullsOverlap(const FVector& PosA, float YawA, const FVector& PosB, float YawB)
	{
		const double YawARad = FMath::DegreesToRadians(static_cast<double>(YawA));
		const double YawBRad = FMath::DegreesToRadians(static_cast<double>(YawB));
		const FVector2D Axes[4] = {
			FVector2D(FMath::Cos(YawARad), FMath::Sin(YawARad)),
			FVector2D(-FMath::Sin(YawARad), FMath::Cos(YawARad)),
			FVector2D(FMath::Cos(YawBRad), FMath::Sin(YawBRad)),
			FVector2D(-FMath::Sin(YawBRad), FMath::Cos(YawBRad))
		};
		const FVector2D CenterA(PosA.X, PosA.Y);
		const FVector2D CenterB(PosB.X, PosB.Y);
		for (const FVector2D& Axis : Axes)
		{
			const auto Project = [&](const FVector2D& Center, double YawRad) -> TPair<double, double>
			{
				const FVector2D F(FMath::Cos(YawRad), FMath::Sin(YawRad));
				const FVector2D R(-F.Y, F.X);
				const double Extent = P8HullHalfLength * FMath::Abs(FVector2D::DotProduct(F, Axis)) + P8HullHalfWidth * FMath::Abs(FVector2D::DotProduct(R, Axis));
				const double Proj = FVector2D::DotProduct(Center, Axis);
				return TPair<double, double>(Proj - Extent, Proj + Extent);
			};
			const TPair<double, double> PA = Project(CenterA, YawARad);
			const TPair<double, double> PB = Project(CenterB, YawBRad);
			if (PA.Value < PB.Key || PB.Value < PA.Key)
			{
				return false;
			}
		}
		return true;
	}

	bool P8VehicleOverlapsOther(const AActor* Self, const FVector& Pos, float YawDeg, const FP8HullList& Hulls)
	{
		for (const FP8VehicleHull& Hull : Hulls)
		{
			if (Hull.Actor.Get() == Self)
			{
				continue;
			}
			if (P8HullsOverlap(Pos, YawDeg, Hull.Center, Hull.YawDeg))
			{
				return true;
			}
		}
		return false;
	}
}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
static void TickSquadDevProbe(URTSSquadMovementSubsystem& System, float DeltaTime);
static void ResetSquadDevProbe();
static void StartSquadDevProbe(URTSSquadMovementSubsystem& System, const TArray<FString>& Args);
static void TickP2Probe(URTSSquadMovementSubsystem& System, float DeltaTime);
static void ResetP2Probe();
static void TickP3Probe(URTSSquadMovementSubsystem& System, float DeltaTime);
static void ResetP3Probe();
#endif

bool URTSSquadMovementSubsystem::DoesSupportWorldType(EWorldType::Type WorldType) const
{
	return WorldType == EWorldType::Game || WorldType == EWorldType::PIE;
}

bool URTSSquadMovementSubsystem::RegisterMember(AActor& Actor)
{
	const IRTSSelectable* Selectable = Cast<IRTSSelectable>(&Actor);
	if (bEnding || Actor.GetWorld() != GetWorld() || !Selectable || Actor.IsActorBeingDestroyed()
		|| (!Selectable->IsSelectionEligible() && !IsLiveCombatMember(&Actor)))
	{
		return false;
	}
	const FName GroupKey = Selectable->GetSelectionGroupKey();
	const FName Key = Selectable->GetSelectionMemberKey();
	if (GroupKey.IsNone() || Key.IsNone())
	{
		return false;
	}
	FGroup& Group = Squads.FindOrAdd(GroupKey);
	if (const FMember* Existing = Group.Members.Find(Key); Existing && Existing->Actor.IsValid())
	{
		return Existing->Actor.Get() == &Actor;
	}
	Group.Members.Add(Key).Actor = &Actor;
	Membership.Add(&Actor, TPair<FName, FName>(GroupKey, Key));
	Actor.OnEndPlay.AddUniqueDynamic(this, &URTSSquadMovementSubsystem::MemberEnded);
	if (IsArmoredVehicleActor(&Actor))
	{
		const FVector VehicleLoc = Actor.GetActorLocation();
		P8MoveLog(Actor.GetWorld(), FString::Printf(TEXT("[P8Move] register vehicle group=%s key=%s pos=(%.0f,%.0f) yaw=%.1f hull=%.0fx%.0f boundR=%.0f"),
			*GroupKey.ToString(), *Key.ToString(), VehicleLoc.X, VehicleLoc.Y, Actor.GetActorRotation().Yaw, P8HullHalfLength * 2.0, P8HullHalfWidth * 2.0, P8VehicleBoundingRadius));
	}
	return true;
}

void URTSSquadMovementSubsystem::UnregisterMember(AActor& Actor)
{
	TPair<FName, FName> Keys;
	if (!Membership.RemoveAndCopyValue(&Actor, Keys))
	{
		return;
	}
	Actor.OnEndPlay.RemoveDynamic(this, &URTSSquadMovementSubsystem::MemberEnded);
	FGroup& Group = Squads.FindChecked(Keys.Key);
	if (const FMember* Member = Group.Members.Find(Keys.Value); Member && Member->Actor == &Actor)
	{
		Group.Members.Remove(Keys.Value);
	}
}

void URTSSquadMovementSubsystem::MemberEnded(AActor* Actor, EEndPlayReason::Type Reason)
{
	if (Actor)
	{
		UnregisterMember(*Actor);
	}
}

void URTSSquadMovementSubsystem::RefreshMembers()
{
	UWorld* World = GetWorld();
	if (bEnding || !World || !World->HasBegunPlay())
	{
		return;
	}
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (It->GetClass()->ImplementsInterface(URTSSelectable::StaticClass()))
		{
			RegisterMember(**It);
		}
	}
	bDiscovered = true;
}

FRTSSquadOrcaResult URTSSquadMovementSubsystem::SolveOrcaStep(UWorld* World, const FRTSSquadOrcaRequest& Request)
{
	FRTSSquadOrcaResult Result;
	if (!World)
	{
		return Result;
	}
	TArray<RTSNavLab::FOrcaNeighbor> Neighbors;
	Neighbors.Reserve(Request.Neighbors.Num());
	for (const FRTSSquadOrcaNeighbor& Source : Request.Neighbors)
	{
		RTSNavLab::FOrcaNeighbor& Neighbor = Neighbors.AddDefaulted_GetRef();
		Neighbor.Pos = Source.Position;
		Neighbor.Vel = Source.Velocity;
		Neighbor.Responsibility = FMath::Clamp(Source.Responsibility, 0.0, 1.0);
	}
	FVector Solved = FVector::ZeroVector;
	const RTSNavLab::EOrcaSolveStatus Status = RTSNavLab::SolveOrca(World, Request.Position, Request.PreferredVelocity,
		Request.DeltaSeconds, Neighbors, Request.Radius, Request.TimeHorizon, Solved);
	Result.bExecuted = true;
	switch (Status)
	{
	case RTSNavLab::EOrcaSolveStatus::FeasibleChanged:
		Result.Status = ERTSSquadOrcaStatus::FeasibleChanged;
		break;
	case RTSNavLab::EOrcaSolveStatus::Infeasible:
		Result.Status = ERTSSquadOrcaStatus::Infeasible;
		break;
	default:
		Result.Status = ERTSSquadOrcaStatus::FeasibleUnchanged;
		break;
	}
	Result.Velocity = Result.Status == ERTSSquadOrcaStatus::Infeasible ? FVector::ZeroVector : Solved;
	return Result;
}

FRTSSquadFeedback URTSSquadMovementSubsystem::Publish(FName Group, const FRTSSquadOrder& Order, EResult Result, FName Member)
{
	const FRTSSquadFeedback Entry{Group, Order.Sequence, Order.Source, Result, Order.Destination, Member};
	if (Feedback.Num() >= 128)
	{
		Feedback.RemoveAt(0, 1, EAllowShrinking::No);
	}
	Feedback.Add(Entry);
	UE_LOG(LogRTSSquadMovement, Log, TEXT("Group=%s Seq=%llu Source=%d Result=%d Member=%s"),
		*Group.ToString(), static_cast<unsigned long long>(Order.Sequence), int32(Order.Source), int32(Result), *Member.ToString());
	return Entry;
}

FRTSSquadFeedback URTSSquadMovementSubsystem::SubmitOrder(FName Key, const FRTSSquadOrder& Requested)
{
	check(IsInGameThread());
	if (bEnding || !GetWorld() || GetWorld()->IsPaused())
	{
		return Publish(Key, Requested, EResult::Paused);
	}
	if (const URTSCombatSimulation* BriefingCombat = GetWorld()->GetSubsystem<URTSCombatSimulation>())
	{
		if (BriefingCombat->IsCampaignBriefingFrozen())
		{
			return Publish(Key, Requested, EResult::Paused);
		}
	}
	if (TerminalLockedSubsystems.Contains(this))
	{
		return Publish(Key, Requested, EResult::Terminal);
	}
	if (const URTSCombatSimulation* Combat = GetWorld()->GetSubsystem<URTSCombatSimulation>())
	{
		if (Combat->IsScenarioStarted() && Combat->GetOutcome() != ERTSCombatOutcome::Ongoing)
		{
			return Publish(Key, Requested, EResult::Terminal);
		}
	}
	if (!bDiscovered)
	{
		RefreshMembers();
	}
	FGroup* Group = Squads.Find(Key);
	if (!Group)
	{
		return Publish(Key, Requested, EResult::UnknownGroup);
	}
	if (Group->Members.IsEmpty())
	{
		return Publish(Key, Requested, EResult::NoMembers);
	}
	// Player authority never applies to enemy groups; reject before any queue, sequence or feedback state changes.
	if (Requested.Source == ERTSSquadOrderSource::Player && IsEnemyCombatGroup(*Group))
	{
		return Publish(Key, Requested, EResult::Protected);
	}
	const bool bMove = Requested.Type == ERTSSquadOrderType::Move;
	const bool bStop = Requested.Type == ERTSSquadOrderType::Stop;
	const bool bRetreat = Requested.Type == ERTSSquadOrderType::Retreat;
	const bool bAttack = Requested.Type == ERTSSquadOrderType::Attack;
	const bool bAttackMove = Requested.Type == ERTSSquadOrderType::AttackMove;
	const bool bHold = Requested.Type == ERTSSquadOrderType::HoldPosition;
	const bool bEnterBuilding = Requested.Type == ERTSSquadOrderType::EnterBuilding;
	if (!bMove && !bStop && !bRetreat && !bAttack && !bAttackMove && !bHold && !bEnterBuilding && Requested.Type != ERTSSquadOrderType::Test)
	{
		return Publish(Key, Requested, EResult::Unsupported);
	}
	// Retreat holds an exclusive lock on the group until it reaches a terminal result.
	if (IsRetreating(Key))
	{
		return Publish(Key, Requested, EResult::Protected);
	}
	URTSCombatSimulation* CombatSystem = GetWorld() ? GetWorld()->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (bEnterBuilding)
	{
		const ERTSGarrisonRequestResult GarrisonRequest = CombatSystem
			? CombatSystem->ValidateGarrisonEnterOrder(Key, Requested.Destination)
			: ERTSGarrisonRequestResult::Unavailable;
		if (GarrisonRequest != ERTSGarrisonRequestResult::Ok)
		{
			EResult Reject = EResult::Protected;
			switch (GarrisonRequest)
			{
			case ERTSGarrisonRequestResult::Disabled:
			case ERTSGarrisonRequestResult::Unavailable: Reject = EResult::Unsupported; break;
			case ERTSGarrisonRequestResult::Paused:
			case ERTSGarrisonRequestResult::Briefing: Reject = EResult::Paused; break;
			case ERTSGarrisonRequestResult::Terminal: Reject = EResult::Terminal; break;
			case ERTSGarrisonRequestResult::Empty: Reject = EResult::NoMembers; break;
			case ERTSGarrisonRequestResult::InvalidDestination: Reject = EResult::InvalidTarget; break;
			default: Reject = EResult::Protected; break;
			}
			return Publish(Key, Requested, Reject);
		}
	}
	if ((Requested.Sequence && Requested.Sequence <= Group->LastSequence) || (!Requested.Sequence && LastSequence == MAX_uint64))
	{
		return Publish(Key, Requested, EResult::StaleSequence);
	}
	const bool bAppend = Requested.bQueue && !bStop && !bRetreat && (Group->Active.IsSet() || !Group->Pending.IsEmpty());
	if (bAppend && Group->Pending.Num() >= QueueCapacity)
	{
		return Publish(Key, Requested, EResult::QueueFull);
	}
	if (bEnterBuilding && bAppend)
	{
		return Publish(Key, Requested, EResult::InvalidParameters);
	}
	if (bMove || bRetreat || bAttack || bAttackMove || bEnterBuilding)
	{
		if (!FMath::IsFinite(Requested.Speed) || Requested.Speed <= 0 || Requested.Speed > 2000
			|| !FMath::IsFinite(Requested.TimeoutSeconds) || Requested.TimeoutSeconds <= 0 || Requested.TimeoutSeconds > 120
			|| uint8(Requested.Formation) > uint8(ERTSFormation::Loose))
		{
			return Publish(Key, Requested, EResult::InvalidParameters);
		}
	}
	if (bAttack)
	{
		FVector TargetDestination;
		ERTSSquadOrderResult AttackFailure = EResult::InvalidTarget;
		if (!ResolveAttackTargetChecked(GetWorld(), Key, Requested.TargetUnitKey, TargetDestination, AttackFailure))
		{
			return Publish(Key, Requested, AttackFailure);
		}
	}
	else if (bMove || bRetreat || bAttackMove)
	{
		FVector Ground;
		if (Requested.Destination.ContainsNaN() || Requested.Destination.GetAbsMax() > 1.e7
			|| !FRTSFormationPlanner::ProjectGround(*GetWorld(), Requested.Destination, 50.0, Ground))
		{
			return Publish(Key, Requested, EResult::InvalidTarget);
		}
		// A tall surface clicked from street level is not a valid street goal.
		bool bNearMemberLayer = false;
		for (const auto& Pair : Group->Members)
		{
			if (const AActor* Actor = Pair.Value.Actor.Get(); Actor && FMath::Abs(Actor->GetActorLocation().Z - Ground.Z) <= 55.0)
			{
				bNearMemberLayer = true;
				break;
			}
		}
		if (!bNearMemberLayer)
		{
			return Publish(Key, Requested, EResult::InvalidTarget);
		}
		bool bGroundClear = false;
		if (P8GroupIsVehicleOnly(*Group))
		{
			// High-level guard: the B outpost / west door footprint is never a vehicle road.
			const FP8RestrictedZone VehicleZone = P8MakeOutpostRestrictedZone(GetWorld());
			if (P8PointInRestrictedZone(Ground, VehicleZone))
			{
				return Publish(Key, Requested, EResult::InvalidTarget);
			}
			bGroundClear = FRTSFormationPlanner::IsClear(*GetWorld(), Ground);
		}
		else
		{
			FP8HullList Hulls;
			P8CollectVehicleHulls(Squads, Hulls);
			if (!Hulls.IsEmpty())
			{
				const FRTSFormationQuery InfantryQuery = P8MakeInfantryVehicleQuery(Hulls);
				bGroundClear = FRTSFormationPlanner::IsClear(*GetWorld(), Ground, InfantryQuery);
			}
			else
			{
				bGroundClear = FRTSFormationPlanner::IsClear(*GetWorld(), Ground);
			}
		}
		if (!bGroundClear)
		{
			return Publish(Key, Requested, EResult::InvalidTarget);
		}
	}
	const bool bProtected = !bRetreat && Group->Active.IsSet() && (!Group->Active->bInterruptible || (!bStop && Requested.Priority < Group->Active->Priority));
	if (!bAppend && bProtected && !bStop)
	{
		return Publish(Key, Requested, EResult::Protected);
	}
	FRTSSquadOrder Order = Requested;
	if (!bAttack)
	{
		Order.TargetUnitKey = NAME_None;
	}
	Order.Sequence = Order.Sequence ? Order.Sequence : LastSequence + 1;
	LastSequence = FMath::Max(LastSequence, Order.Sequence);
	Group->LastSequence = Order.Sequence;
	if (bAppend)
	{
		Group->Pending.Add(Order);
		return Publish(Key, Order, EResult::Queued);
	}
	for (const FRTSSquadOrder& Pending : Group->Pending)
	{
		Publish(Key, Pending, EResult::Cancelled);
	}
	Group->Pending.Reset();
	if (bProtected)
	{
		return Publish(Key, Order, EResult::Protected);
	}
	bool bReplacedActiveMove = false;
	if (Group->Active.IsSet())
	{
		bReplacedActiveMove = !bStop && IsMovingOrderType(Group->Active->Type) && IsMovingOrderType(Order.Type);
		FinishOrder(Key, *Group, bStop ? EResult::Stopped : EResult::Replaced);
	}
	if (bStop)
	{
		ClearMotion(*Group);
		if (CombatSystem) { CombatSystem->NotifyGarrisonExternalOrder(Key); }
		return Publish(Key, Order, EResult::Stopped);
	}
	if (bEnterBuilding && CombatSystem && !CombatSystem->BeginGarrisonEnter(Key))
	{
		return Publish(Key, Order, EResult::Protected);
	}
	const bool bStarted = BeginOrder(Key, *Group, Order);
	if (bStarted && !bEnterBuilding && CombatSystem)
	{
		CombatSystem->NotifyGarrisonExternalOrder(Key);
	}
	else if (!bStarted && bEnterBuilding && CombatSystem)
	{
		CombatSystem->NotifyGarrisonEnterFailed(Key);
	}
	if (bStarted && bReplacedActiveMove && RTSNavLab::Mode3Active(GetWorld()))
	{
		RTSNavLab::MarkMode3ReplacedOrder(GetWorld(), Key, Order.Sequence);
		for (auto& Unit : Group->Members)
		{
			if (AActor* MemberActor = Unit.Value.Actor.Get())
			{
				RTSNavLab::ResetAgentPrediction(GetWorld(), MemberActor);
			}
		}
	}
	return Feedback.Last();
}

TArray<FRTSSquadFeedback> URTSSquadMovementSubsystem::SubmitOrders(TConstArrayView<FName> Groups, const FRTSSquadOrder& Order)
{
	TSet<FName> Seen;
	TArray<FRTSSquadFeedback> Results;
	for (FName Key : Groups)
	{
		if (!Seen.Contains(Key))
		{
			Seen.Add(Key);
			Results.Add(SubmitOrder(Key, Order));
		}
	}
	return Results;
}

FRTSSquadFeedback URTSSquadMovementSubsystem::CancelOrder(FName Key, uint64 Sequence)
{
	check(IsInGameThread());
	FRTSSquadOrder Request;
	Request.Sequence = Sequence;
	if (bEnding || !GetWorld() || GetWorld()->IsPaused())
	{
		return Publish(Key, Request, EResult::Paused);
	}
	if (const URTSCombatSimulation* BriefingCombat = GetWorld()->GetSubsystem<URTSCombatSimulation>())
	{
		if (BriefingCombat->IsCampaignBriefingFrozen())
		{
			return Publish(Key, Request, EResult::Paused);
		}
	}
	if (TerminalLockedSubsystems.Contains(this))
	{
		return Publish(Key, Request, EResult::Terminal);
	}
	if (FGroup* Group = Squads.Find(Key))
	{
		// CancelOrder has no source parameter; enemy groups are AI-owned and cannot be cancelled through the player-facing path.
		if (IsEnemyCombatGroup(*Group))
		{
			return Publish(Key, Request, EResult::Protected);
		}
		if (Group->Active.IsSet() && Group->Active->Type == ERTSSquadOrderType::Retreat)
		{
			return Publish(Key, *Group->Active, EResult::Protected);
		}
		if (Group->Active.IsSet() && Group->Active->Sequence == Sequence)
		{
			if (!Group->Active->bInterruptible)
			{
				return Publish(Key, *Group->Active, EResult::Protected);
			}
			FinishOrder(Key, *Group, EResult::Cancelled);
			return Feedback.Last();
		}
		for (int32 I = 0; I < Group->Pending.Num(); ++I)
		{
			if (Group->Pending[I].Sequence == Sequence)
			{
				const FRTSSquadOrder Cancelled = Group->Pending[I];
				Group->Pending.RemoveAt(I);
				return Publish(Key, Cancelled, EResult::Cancelled);
			}
		}
		return Publish(Key, Request, EResult::StaleSequence);
	}
	return Publish(Key, Request, EResult::UnknownGroup);
}

bool URTSSquadMovementSubsystem::IsTerminalLocked() const
{
	return TerminalLockedSubsystems.Contains(this);
}

void URTSSquadMovementSubsystem::LockForTerminal()
{
	check(IsInGameThread());
	if (TerminalLockedSubsystems.Contains(this))
	{
		return;
	}
	TerminalLockedSubsystems.Add(this);
	for (const FName& Key : SortedKeys(Squads))
	{
		FGroup* Group = Squads.Find(Key);
		if (!Group)
		{
			continue;
		}
		for (const FRTSSquadOrder& Pending : Group->Pending)
		{
			Publish(Key, Pending, EResult::Cancelled);
		}
		Group->Pending.Reset();
		if (Group->Active.IsSet())
		{
			const FRTSSquadOrder ActiveCopy = *Group->Active;
			RTSNavLab::ClearMode3Order(GetWorld(), Key, ActiveCopy.Sequence);
			Publish(Key, ActiveCopy, EResult::Stopped);
			if (ActiveCopy.Type == ERTSSquadOrderType::EnterBuilding)
			{
				if (URTSCombatSimulation* Combat = GetWorld() ? GetWorld()->GetSubsystem<URTSCombatSimulation>() : nullptr)
				{
					Combat->NotifyGarrisonEnterFailed(Key);
				}
			}
			Group->Active.Reset();
		}
		Group->Elapsed = 0.0f;
		ClearMotion(*Group);
	}
	ExitLanes.Reset();
	MemberMotionProgress.Reset();
	ResetRTSTurnDebugLog();
	UE_LOG(LogRTSSquadMovement, Display, TEXT("Terminal lock: all active/pending/standby orders stopped"));
}

bool URTSSquadMovementSubsystem::IsRetreating(FName Key) const
{
	const FGroup* Group = Squads.Find(Key);
	return Group && Group->Active.IsSet() && Group->Active->Type == ERTSSquadOrderType::Retreat;
}

bool URTSSquadMovementSubsystem::IsRetreating() const
{
	for (const TPair<FName, FGroup>& Pair : Squads)
	{
		if (Pair.Value.Active.IsSet() && Pair.Value.Active->Type == ERTSSquadOrderType::Retreat)
		{
			return true;
		}
	}
	return false;
}

void URTSSquadMovementSubsystem::SetSquadSpeedScale(FName Key, float Scale)
{
	check(IsInGameThread());
	if (!bDiscovered)
	{
		RefreshMembers();
	}
	if (FGroup* Group = Squads.Find(Key))
	{
		Group->SpeedScale = NormalizeSquadSpeedScale(Scale);
	}
}

void URTSSquadMovementSubsystem::SetSquadSpeedScale(float Scale)
{
	check(IsInGameThread());
	GlobalSquadSpeedScales.Add(this, NormalizeSquadSpeedScale(Scale));
}

TArray<FRTSSquadMemberState> URTSSquadMovementSubsystem::GetMembers(FName Key) const
{
	TArray<FRTSSquadMemberState> States;
	if (const FGroup* Group = Squads.Find(Key))
	{
		for (FName MemberKey : SortedKeys(Group->Members))
		{
			const FMember& Member = Group->Members.FindChecked(MemberKey);
			if (Member.Actor.IsValid())
			{
				States.Add({MemberKey, Member.Actor, Member.Slot, Member.bArrived});
			}
		}
	}
	return States;
}

bool URTSSquadMovementSubsystem::HasGroup(FName Key) const
{
	return Squads.Contains(Key);
}

bool URTSSquadMovementSubsystem::RemoveEmptyGroupIfPristine(FName Key)
{
	const FGroup* Group = Squads.Find(Key);
	if (!Group)
	{
		return false;
	}
	if (!Group->Members.IsEmpty() || Group->Active.IsSet() || Group->Pending.Num() > 0
		|| Group->Center.IsSet() || Group->LastSequence != 0 || Group->Elapsed != 0.0f
		|| Group->SpeedScale != 1.0f || Group->bTemporaryPause || Group->bTargetInvalid)
	{
		return false;
	}
	for (const TPair<TWeakObjectPtr<AActor>, TPair<FName, FName>>& Pair : Membership)
	{
		if (Pair.Value.Key == Key)
		{
			return false;
		}
	}
	return Squads.Remove(Key) > 0;
}

FRTSSquadQueueSnapshot URTSSquadMovementSubsystem::GetQueueSnapshot(FName Key) const
{
	FRTSSquadQueueSnapshot Snapshot;
	Snapshot.Group = Key;
	if (const FGroup* Group = Squads.Find(Key))
	{
		Snapshot.bValid = true;
		Snapshot.bHasActive = Group->Active.IsSet();
		Snapshot.bTemporaryPause = Group->bTemporaryPause;
		Snapshot.bHolding = Group->Active.IsSet() && Group->Active->Type == ERTSSquadOrderType::HoldPosition;
		Snapshot.ActiveElapsedSeconds = Group->Elapsed;
		if (Group->Active.IsSet())
		{
			Snapshot.Active = *Group->Active;
			Snapshot.Ordered.Add(Snapshot.Active);
		}
		Snapshot.Pending = Group->Pending;
		Snapshot.Ordered.Append(Group->Pending);
	}
	return Snapshot;
}

bool URTSSquadMovementSubsystem::TryGetQueueSnapshot(FName Key, FRTSSquadQueueSnapshot& OutSnapshot) const
{
	OutSnapshot = GetQueueSnapshot(Key);
	return OutSnapshot.bValid;
}

bool URTSSquadMovementSubsystem::GetActiveOrder(FName Key, FRTSSquadOrder& OutOrder) const
{
	if (const FGroup* Group = Squads.Find(Key))
	{
		if (Group->Active.IsSet())
		{
			OutOrder = *Group->Active;
			return true;
		}
	}
	return false;
}

bool URTSSquadMovementSubsystem::ResolveAttackDestination(FName Key, FName TargetUnitKey, FVector& OutDestination) const
{
	ERTSSquadOrderResult Failure = ERTSSquadOrderResult::InvalidTarget;
	return ResolveAttackTargetChecked(GetWorld(), Key, TargetUnitKey, OutDestination, Failure);
}

bool URTSSquadMovementSubsystem::BeginOrder(FName Key, FGroup& Group, const FRTSSquadOrder& Order)
{
	if (Order.Type == ERTSSquadOrderType::Test)
	{
		Publish(Key, Order, EResult::TestReceived);
		return true;
	}
	FRTSSquadOrder ActiveOrder = Order;
	if (ActiveOrder.Type == ERTSSquadOrderType::Attack)
	{
		FVector TargetDestination;
		ERTSSquadOrderResult AttackFailure = EResult::InvalidTarget;
		if (!ResolveAttackTargetChecked(GetWorld(), Key, ActiveOrder.TargetUnitKey, TargetDestination, AttackFailure))
		{
			Publish(Key, Order, AttackFailure);
			return false;
		}
		ActiveOrder.Destination = TargetDestination;
	}
	ClearMotion(Group);
	Group.Active = ActiveOrder;
	Group.Elapsed = 0;
	Group.bTemporaryPause = false;
	Group.bTargetInvalid = false;
	Publish(Key, ActiveOrder, EResult::Accepted);
	return true;
}

void URTSSquadMovementSubsystem::ClearMotion(FGroup& Group)
{
	Group.Center.Reset();
	Group.bTemporaryPause = false;
	Group.bTargetInvalid = false;
	for (auto& Pair : Group.Members)
	{
		const auto Actor = Pair.Value.Actor;
		if (Pair.Value.bTurnActive)
		{
			TurnTelemetryEnd(Pair.Value, Actor.Get(), TEXT("cleared"));
		}
		ExitLanes.Remove(Actor);
		MemberMotionProgress.Remove(Actor);
		Pair.Value = FMember{};
		Pair.Value.Actor = Actor;
	}
}

void URTSSquadMovementSubsystem::FinishOrder(FName Key, FGroup& Group, EResult Result, FName Member)
{
	check(Group.Active.IsSet());
	const ERTSSquadOrderType FinishedType = Group.Active->Type;
	RTSNavLab::ClearMode3Order(GetWorld(), Key, Group.Active->Sequence);
	Publish(Key, *Group.Active, Result, Member);
	Group.Active.Reset();
	Group.bTemporaryPause = false;
	Group.bTargetInvalid = false;
	if (Result != EResult::Arrived)
	{
		ClearMotion(Group);
	}
	if (FinishedType == ERTSSquadOrderType::EnterBuilding)
	{
		if (URTSCombatSimulation* Combat = GetWorld() ? GetWorld()->GetSubsystem<URTSCombatSimulation>() : nullptr)
		{
			if (Result == EResult::Arrived) { Combat->NotifyGarrisonEnterArrived(Key); }
			else { Combat->NotifyGarrisonEnterFailed(Key); }
		}
	}
}

bool URTSSquadMovementSubsystem::ReserveSlots(FName Key, FGroup& Group, const TArray<FName>& MemberKeys)
{
	if (Group.Active.IsSet() && Group.Active->Type == ERTSSquadOrderType::EnterBuilding)
	{
		UWorld* GarrisonWorld = GetWorld();
		URTSCombatSimulation* Combat = GarrisonWorld ? GarrisonWorld->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (!Combat || MemberKeys.IsEmpty())
		{
			return false;
		}
		TArray<FVector> GarrisonSlots;
		if (!Combat->ReserveGarrisonSlots(Key, MemberKeys, GarrisonSlots) || GarrisonSlots.Num() != MemberKeys.Num())
		{
			return false;
		}
		for (const FVector& Slot : GarrisonSlots)
		{
			FVector Grounded = FVector::ZeroVector;
			if (!FRTSFormationPlanner::ProjectGround(*GarrisonWorld, Slot, 45.0, Grounded)
				|| FMath::Abs(Grounded.Z - Slot.Z) > 8.0
				|| !FRTSFormationPlanner::IsClear(*GarrisonWorld, Slot))
			{
				return false;
			}
		}
		Group.Center = Combat->GetGarrisonCenter();
		for (int32 Index = 0; Index < MemberKeys.Num(); ++Index)
		{
			FMember& Assigned = Group.Members.FindChecked(MemberKeys[Index]);
			Assigned.Slot = GarrisonSlots[Index];
		}
		// Members closest to the west door lead the entry column (they were assigned the deepest slots).
		const FVector DoorLocation = Combat->GetCampaignOutpostDoorLocation();
		TArray<FName> Ranked = MemberKeys;
		Ranked.Sort([&](const FName& A, const FName& B)
		{
			const FMember& MA = Group.Members.FindChecked(A);
			const FMember& MB = Group.Members.FindChecked(B);
			const double DA = FVector::DistSquared2D(MA.Actor->GetActorLocation(), DoorLocation);
			const double DB = FVector::DistSquared2D(MB.Actor->GetActorLocation(), DoorLocation);
			if (DA != DB) { return DA < DB; }
			const double SA = FVector::DistSquared2D(MA.Actor->GetActorLocation(), *MA.Slot);
			const double SB = FVector::DistSquared2D(MB.Actor->GetActorLocation(), *MB.Slot);
			return SA == SB ? FNameLexicalLess()(A, B) : SA < SB;
		});
		for (int32 Rank = 0; Rank < Ranked.Num(); ++Rank)
		{
			Group.Members.FindChecked(Ranked[Rank]).PriorityRank = Rank;
		}
		return true;
	}
	if (P8GroupIsVehicleOnly(Group))
	{
		// Vehicle reservation: the destination itself must satisfy the 245 cm corner circle, other
		// vehicles and the B outpost restriction zone; no exit lane or zipper is created for vehicles.
		UWorld* VehicleWorld = GetWorld();
		FP8HullList Hulls;
		P8CollectVehicleHulls(Squads, Hulls);
		FP8HullList OtherHulls;
		for (const FP8VehicleHull& Hull : Hulls)
		{
			bool bOwnGroup = false;
			for (const auto& OwnPair : Group.Members)
			{
				if (OwnPair.Value.Actor == Hull.Actor)
				{
					bOwnGroup = true;
					break;
				}
			}
			if (!bOwnGroup)
			{
				OtherHulls.Add(Hull);
			}
		}
		const FP8RestrictedZone Zone = P8MakeOutpostRestrictedZone(VehicleWorld);
		const FRTSFormationQuery VehicleQuery = P8MakeVehiclePlannerQuery(nullptr, OtherHulls, Zone);
		FVector VehicleCentroid = FVector::ZeroVector;
		for (FName MemberKey : MemberKeys)
		{
			if (const AActor* Actor = Group.Members.FindChecked(MemberKey).Actor.Get())
			{
				VehicleCentroid += Actor->GetActorLocation();
			}
		}
		VehicleCentroid /= FMath::Max(1, MemberKeys.Num());
		const FRTSSquadOrder& VehicleOrder = *Group.Active;
		const FVector VehicleFacing = (VehicleOrder.Destination - VehicleCentroid).GetSafeNormal2D();
		TArray<FVector> Reserved;
		for (const auto& Pair : Squads)
		{
			if (Pair.Key == Key)
			{
				continue;
			}
			for (const auto& Other : Pair.Value.Members)
			{
				const AActor* Actor = Other.Value.Actor.Get();
				if (!Actor)
				{
					continue;
				}
				if (Other.Value.Slot.IsSet())
				{
					Reserved.Add(*Other.Value.Slot);
				}
				Reserved.Add(Actor->GetActorLocation());
			}
		}
		for (int32 Candidate = 0; Candidate < 41; ++Candidate)
		{
			const int32 Ring = Candidate ? 1 + (Candidate - 1) / 8 : 0;
			const double Angle = (Candidate - 1) % 8 * UE_PI / 4.0;
			FVector Center = VehicleOrder.Destination + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0) * (Ring * 410.0);
			if (!VehicleWorld || P8PointInRestrictedZone(Center, Zone)
				|| !FRTSFormationPlanner::ProjectGround(*VehicleWorld, Center, 48.0, Center)
				|| !FRTSFormationPlanner::IsClear(*VehicleWorld, Center, VehicleQuery))
			{
				continue;
			}
			TArray<FVector> Slots = FRTSFormationPlanner::MakeSlots(VehicleOrder.Formation, MemberKeys.Num(), Center, VehicleFacing);
			bool bFits = Slots.Num() == MemberKeys.Num();
			for (int32 I = 0; I < Slots.Num() && bFits; ++I)
			{
				FVector& Slot = Slots[I];
				if (P8PointInRestrictedZone(Slot, Zone)
					|| !FRTSFormationPlanner::ProjectGround(*VehicleWorld, Slot, 45.0, Slot)
					|| !FRTSFormationPlanner::IsClear(*VehicleWorld, Slot, VehicleQuery)
					|| FMath::Abs(Slot.Z - Center.Z) > FRTSFormationPlanner::MaxStep)
				{
					bFits = false;
					break;
				}
				for (int32 J = I + 1; J < Slots.Num() && bFits; ++J)
				{
					if (FVector::DistSquared2D(Slots[I], Slots[J]) < FMath::Square(P8VehicleSlotSeparation))
					{
						bFits = false;
					}
				}
				for (const FVector& R : Reserved)
				{
					if (FVector::DistSquared2D(R, Slot) < FMath::Square(P8VehicleVsInfantrySeparation))
					{
						bFits = false;
						break;
					}
				}
			}
			if (!bFits)
			{
				continue;
			}
			Group.Center = Center;
			for (int32 I = 0; I < MemberKeys.Num(); ++I)
			{
				FMember& Assigned = Group.Members.FindChecked(MemberKeys[I]);
				Assigned.Slot = Slots[I];
				Assigned.PriorityRank = I;
			}
			return true;
		}
		return false;
	}
	FP8HullList SlotHulls;
	P8CollectVehicleHulls(Squads, SlotHulls);
	const bool bSlotVehicles = !SlotHulls.IsEmpty();
	FRTSFormationQuery SlotQuery;
	if (bSlotVehicles)
	{
		SlotQuery = P8MakeInfantryVehicleQuery(SlotHulls);
	}
	const auto SlotIsClear = [&](const FVector& P) -> bool
	{
		return bSlotVehicles ? FRTSFormationPlanner::IsClear(*GetWorld(), P, SlotQuery) : FRTSFormationPlanner::IsClear(*GetWorld(), P);
	};
	const auto SlotCanStep = [&](const FVector& A, const FVector& B) -> bool
	{
		return bSlotVehicles ? FRTSFormationPlanner::CanStep(*GetWorld(), A, B, SlotQuery) : FRTSFormationPlanner::CanStep(*GetWorld(), A, B);
	};
	FVector Centroid = FVector::ZeroVector;
	for (FName MemberKey : MemberKeys)
	{
		Centroid += Group.Members.FindChecked(MemberKey).Actor->GetActorLocation();
	}
	Centroid /= MemberKeys.Num();
	const FRTSSquadOrder& Order = *Group.Active;
	const FVector Facing = (Order.Destination - Centroid).GetSafeNormal2D();
	TArray<FVector> Reserved;
	TArray<FVector> OtherCenters;
	const FVector Across(-Facing.Y, Facing.X, 0);
	FExitLane Lane{Facing, FVector::ZeroVector, {}};
	bool bFollowingLane = false;
	for (const auto& Pair : Squads)
	{
		if (Pair.Key == Key)
		{
			continue;
		}
		// Detect flow from positions and orders, independent of which squad was selected first.
		if (Order.Formation == ERTSFormation::Compact && !Facing.IsNearlyZero() && Pair.Value.Active.IsSet() && !P8GroupIsVehicleOnly(Pair.Value))
		{
			const FVector End = Pair.Value.Active->Destination;
			const FVector Offset = End - Order.Destination;
			const double Ahead = FVector::DotProduct(Offset, Facing);
			if (FMath::Abs(FVector::DotProduct(Offset, Across)) <= BodySeparation && FMath::Abs(Offset.Z) < 140.0
				&& FMath::Abs(Ahead) >= 2.0 * BodySeparation)
			{
				FVector Mean = FVector::ZeroVector;
				int32 N = 0;
				for (const auto& Unit : Pair.Value.Members)
				{
					if (const AActor* Other = Unit.Value.Actor.Get()) { Mean += Other->GetActorLocation(); ++N; }
				}
				if (N > 0)
				{
					Mean /= N;
					const FVector NearEnd = Ahead > 0.0 ? Order.Destination : End;
					if (FVector::DotProduct((End - Mean).GetSafeNormal2D(), Facing) > 0.96
						&& FVector::DotProduct(NearEnd - Mean, Facing) > 0.0 && FVector::DotProduct(NearEnd - Centroid, Facing) > 0.0)
					{
						if (Ahead > 0.0) { Lane.FollowingOrders.Add(Pair.Value.Active->Sequence); }
						else { bFollowingLane = true; }
					}
				}
			}
		}
		if (Pair.Value.Center.IsSet() && !Pair.Value.Members.IsEmpty())
		{
			OtherCenters.Add(*Pair.Value.Center);
		}
		for (const auto& Other : Pair.Value.Members)
		{
			if (const AActor* Actor = Other.Value.Actor.Get())
			{
				if (Other.Value.Slot.IsSet())
				{
					Reserved.Add(*Other.Value.Slot);
					if (const FExitLane* Waiting = ExitLanes.Find(Other.Value.Actor)) { Reserved.Add(Waiting->Home); }
				}
				else if (!Pair.Value.Active.IsSet())
				{
					Reserved.Add(Actor->GetActorLocation());
				}
			}
		}
	}
	// Prefer the clicked center; bounded rings find space for this entire formation, never stack slots.
	for (int32 Candidate = 0; Candidate < 41; ++Candidate)
	{
		const int32 Ring = Candidate ? 1 + (Candidate - 1) / 8 : 0;
		const double Angle = (Candidate - 1) % 8 * UE_PI / 4.0;
		FVector Center = Order.Destination + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0) * (Ring * 410.0);
		if (OtherCenters.ContainsByPredicate([&](const FVector& Other) { return FVector::DistSquared2D(Other, Center) < FMath::Square(700.0); })
			|| !FRTSFormationPlanner::ProjectGround(*GetWorld(), Center, 48.0, Center) || !SlotIsClear(Center))
		{
			continue;
		}
		TArray<FVector> Slots = FRTSFormationPlanner::MakeSlots(Order.Formation, MemberKeys.Num(), Center, Facing);
		bool bFits = true;
		for (FVector& Slot : Slots)
		{
			if (Reserved.ContainsByPredicate([&](const FVector& Other) { return FVector::DistSquared2D(Other, Slot) < FMath::Square(335.0); })
				|| !FRTSFormationPlanner::ProjectGround(*GetWorld(), Slot, 45.0, Slot) || !SlotIsClear(Slot)
				|| FMath::Abs(Slot.Z - Center.Z) > FRTSFormationPlanner::MaxStep)
			{
				bFits = false;
				break;
			}
		}
		if (!bFits)
		{
			continue;
		}
		Group.Center = Center;
		// Keep a clear centre strip. Split each three-wide row, alternating the extra
		// member left/right. Preserve lateral order so the return legs cannot cross.
		const TArray<FVector> Homes = Slots;
		bool bHoldLane = !Lane.FollowingOrders.IsEmpty() && Candidate == 0;
		if (bHoldLane)
		{
			const double Inner = BodySeparation + 0.55 * FRTSFormationPlanner::Spacing;
			for (int32 I = 0; I < Slots.Num(); ++I)
			{
				const int32 Row = I / 3;
				const int32 Width = FMath::Min(3, Slots.Num() - 3 * Row);
				const int32 Split = (Width + (Row % 2)) / 2;
				const int32 Col = I % 3;
				const double Lateral = Col < Split ? -Inner - (Split - Col - 1) * FRTSFormationPlanner::Spacing
					: Inner + (Col - Split) * FRTSFormationPlanner::Spacing;
				FVector Shoulder = Homes[I] + Across * (Lateral - FVector::DotProduct(Homes[I] - Center, Across));
				if (!FRTSFormationPlanner::ProjectGround(*GetWorld(), Shoulder, 45.0, Shoulder)
					|| !SlotCanStep(Shoulder, Homes[I]) || !SlotIsClear(Shoulder)
					|| Reserved.ContainsByPredicate([&](const FVector& R) { return FVector::DistSquared2D(R, Shoulder) < FMath::Square(335.0); }))
				{
					bHoldLane = false;
					Slots = Homes;
					break;
				}
				Slots[I] = Shoulder;
			}
		}
		// Deterministic global minimum-sum squared-distance one-to-one matching (Hungarian, O(n^3)).
		const int32 Count = MemberKeys.Num();
		TArray<double> Cost;
		Cost.SetNumUninitialized(Count * Count);
		for (int32 M = 0; M < Count; ++M)
		{
			const FVector From = Group.Members.FindChecked(MemberKeys[M]).Actor->GetActorLocation();
			for (int32 S = 0; S < Count; ++S)
			{
				Cost[M * Count + S] = FVector::DistSquared2D(From, Slots[S]);
			}
		}
		TArray<double> U, V, Minv;
		TArray<int32> P, Way;
		TArray<bool> Used;
		U.Init(0.0, Count + 1);
		V.Init(0.0, Count + 1);
		P.Init(0, Count + 1);
		Way.Init(0, Count + 1);
		for (int32 I = 1; I <= Count; ++I)
		{
			P[0] = I;
			int32 J0 = 0;
			Minv.Init(TNumericLimits<double>::Max(), Count + 1);
			Used.Init(false, Count + 1);
			do
			{
				Used[J0] = true;
				const int32 I0 = P[J0];
				double Delta = TNumericLimits<double>::Max();
				int32 J1 = 0;
				for (int32 J = 1; J <= Count; ++J)
				{
					if (!Used[J])
					{
						const double Cur = Cost[(I0 - 1) * Count + (J - 1)] - U[I0] - V[J];
						if (Cur < Minv[J])
						{
							Minv[J] = Cur;
							Way[J] = J0;
						}
						if (Minv[J] < Delta)
						{
							Delta = Minv[J];
							J1 = J;
						}
					}
				}
				for (int32 J = 0; J <= Count; ++J)
				{
					if (Used[J])
					{
						U[P[J]] += Delta;
						V[J] -= Delta;
					}
					else
					{
						Minv[J] -= Delta;
					}
				}
				J0 = J1;
			} while (P[J0] != 0);
			do
			{
				const int32 J1 = Way[J0];
				P[J0] = P[J1];
				J0 = J1;
			} while (J0);
		}
		for (int32 J = 1; J <= Count; ++J)
		{
			FMember& Assigned = Group.Members.FindChecked(MemberKeys[P[J] - 1]);
			Assigned.Slot = Slots[J - 1];
			if (bHoldLane || bFollowingLane)
			{
				FExitLane& Route = ExitLanes.Add(Assigned.Actor, Lane);
				Route.Home = Homes[J - 1];
				if (!bHoldLane) { Route.FollowingOrders.Reset(); }
			}
		}
		// Deterministic right-of-way on the original Hungarian pairing, so the approach
		// behaviour before the shared Turn is unchanged.
		TArray<FName> Ranked = MemberKeys;
		Ranked.Sort([&](const FName& A, const FName& B)
		{
			const FMember& MA = Group.Members.FindChecked(A);
			const FMember& MB = Group.Members.FindChecked(B);
			const double DA = FVector::DistSquared2D(MA.Actor->GetActorLocation(), *MA.Slot);
			const double DB = FVector::DistSquared2D(MB.Actor->GetActorLocation(), *MB.Slot);
			return DA == DB ? FNameLexicalLess()(A, B) : DA < DB;
		});
		for (int32 Rank = 0; Rank < Ranked.Num(); ++Rank)
		{
			Group.Members.FindChecked(Ranked[Rank]).PriorityRank = Rank;
		}
		// Entry zipper for members already holding an exit lane: validate the lateral move to
		// the birth-row axis point, the straight run to this squad's Turn, and Turn to slot.
		if (bHoldLane || bFollowingLane)
		{
			const FVector Axis = Facing.GetSafeNormal2D();
			const FVector AxisAcross(-Axis.Y, Axis.X, 0);
			const auto SegmentClear = [&](const FVector& Start, const FVector& End) -> bool
			{
				const double Len = FVector::Dist2D(Start, End);
				const int32 Steps = FMath::Max(1, FMath::CeilToInt(Len / 60.0));
				FVector Prev = Start;
				for (int32 S = 1; S <= Steps; ++S)
				{
					FVector Point = FMath::Lerp(Start, End, static_cast<double>(S) / Steps);
					if (!FRTSFormationPlanner::ProjectGround(*GetWorld(), Point, 48.0, Point)
						|| !SlotCanStep(Prev, Point))
					{
						return false;
					}
					Prev = Point;
				}
				return true;
			};
			struct FMergeCandidate { TWeakObjectPtr<AActor> Actor; FName Key; double Along = 0.0; double AbsLat = 0.0; double Lat = 0.0; };
			TArray<FMergeCandidate> Candidates;
			for (const auto& Pair : Group.Members)
			{
				AActor* Actor = Pair.Value.Actor.Get();
				FExitLane* Route = Actor ? ExitLanes.Find(Actor) : nullptr;
				if (!Actor || !Route || !Pair.Value.Slot.IsSet())
				{
					continue;
				}
				const FVector StartFeet = Actor->GetActorLocation();
				FVector Turn = *Group.Center - Route->Axis * FRTSFormationPlanner::Spacing;
				FVector MergePoint = *Group.Center + Route->Axis * FVector::DotProduct(StartFeet - *Group.Center, Route->Axis);
				MergePoint.Z = StartFeet.Z;
				bool bValid = FRTSFormationPlanner::ProjectGround(*GetWorld(), Turn, 48.0, Turn)
					&& FRTSFormationPlanner::ProjectGround(*GetWorld(), MergePoint, 48.0, MergePoint);
				const double Straight = bValid ? FVector::DotProduct(Turn - MergePoint, Route->Axis) : 0.0;
				if (bValid && Straight > ArrivalDistance
					&& (FVector::Dist2D(StartFeet, MergePoint) <= ArrivalDistance || SegmentClear(StartFeet, MergePoint))
					&& SegmentClear(MergePoint, Turn) && SegmentClear(Turn, *Pair.Value.Slot))
				{
					Route->bMerge = true;
					Route->Turn = Turn;
					Route->MergePoint = MergePoint;
					Route->Group = Key;
					const FVector Relative = StartFeet - *Group.Center;
					Candidates.Add({Actor, Pair.Key, FVector::DotProduct(Relative, Route->Axis),
						FMath::Abs(FVector::DotProduct(Relative, AxisAcross)), FVector::DotProduct(Relative, AxisAcross)});
				}
			}
			Candidates.Sort([](const FMergeCandidate& A, const FMergeCandidate& B)
			{
				if (FMath::Abs(A.Along - B.Along) > MergeRowTolerance)
				{
					return A.Along > B.Along;
				}
				if (FMath::Abs(A.AbsLat - B.AbsLat) > 1.0)
				{
					return A.AbsLat < B.AbsLat;
				}
				if (FMath::Abs(A.Lat - B.Lat) > 1.0)
				{
					return A.Lat < B.Lat;
				}
				return FNameLexicalLess()(A.Key, B.Key);
			});
			for (int32 Rank = 0; Rank < Candidates.Num(); ++Rank)
			{
				if (FExitLane* Route = ExitLanes.Find(Candidates[Rank].Actor))
				{
					Route->MergeOrder = Rank;
				}
			}
			// Once every member has a valid route to the shared Turn, the original
			// per-start Hungarian pairing is stale. Reassign whole (Slot, Home) pairs
			// in MergeOrder, farthest from the common Turn first, so the leader clears
			// the near slots before the followers stop there.
			if (Candidates.Num() == Count && Count == Group.Members.Num())
			{
				struct FExitPair
				{
					FVector Slot = FVector::ZeroVector;
					FVector Home = FVector::ZeroVector;
					double DistanceSq = 0.0;
				};
				const FVector CommonTurn = *Group.Center - Axis * FRTSFormationPlanner::Spacing;
				TArray<FExitPair, TInlineAllocator<8>> Pairs;
				bool bAllValid = true;
				for (const FMergeCandidate& Entry : Candidates)
				{
					const FMember& Member = Group.Members.FindChecked(Entry.Key);
					const AActor* Actor = Entry.Actor.Get();
					const FExitLane* Route = Actor ? ExitLanes.Find(Actor) : nullptr;
					if (!Route || !Route->bMerge || !Member.Slot.IsSet())
					{
						bAllValid = false;
						break;
					}
					Pairs.Add({*Member.Slot, Route->Home, FVector::DistSquared2D(*Member.Slot, CommonTurn)});
				}
				if (bAllValid && Pairs.Num() == Count)
				{
					Pairs.Sort([](const FExitPair& A, const FExitPair& B)
					{
						if (FMath::Abs(A.DistanceSq - B.DistanceSq) > 1.0)
						{
							return A.DistanceSq > B.DistanceSq;
						}
						if (FMath::Abs(A.Slot.X - B.Slot.X) > 1.0) { return A.Slot.X < B.Slot.X; }
						if (FMath::Abs(A.Slot.Y - B.Slot.Y) > 1.0) { return A.Slot.Y < B.Slot.Y; }
						return A.Slot.Z < B.Slot.Z;
					});
					bool bAssignValid = true;
					for (int32 Rank = 0; Rank < Count && bAssignValid; ++Rank)
					{
						const AActor* Actor = Candidates[Rank].Actor.Get();
						const FExitLane* Route = Actor ? ExitLanes.Find(Actor) : nullptr;
						if (!Actor || !Route || !Route->bMerge)
						{
							bAssignValid = false;
							break;
						}
						const FVector StartFeet = Actor->GetActorLocation();
						const FVector& NewSlot = Pairs[Rank].Slot;
						FVector GroundedSlot;
						if (!FRTSFormationPlanner::ProjectGround(*GetWorld(), NewSlot, 48.0, GroundedSlot)
							|| (FVector::Dist2D(StartFeet, Route->MergePoint) > ArrivalDistance && !SegmentClear(StartFeet, Route->MergePoint))
							|| !SegmentClear(Route->MergePoint, Route->Turn)
							|| !SegmentClear(Route->Turn, NewSlot)
							|| !SlotCanStep(Route->Turn, NewSlot))
						{
							bAssignValid = false;
						}
					}
					if (bAssignValid)
					{
						for (int32 Rank = 0; Rank < Count; ++Rank)
						{
							FMember& Member = Group.Members.FindChecked(Candidates[Rank].Key);
							if (FExitLane* Route = ExitLanes.Find(Candidates[Rank].Actor))
							{
								Member.Slot = Pairs[Rank].Slot;
								Route->Home = Pairs[Rank].Home;
							}
						}
					}
				}
			}
		}
		return true;
	}
	return false;
}

bool URTSSquadMovementSubsystem::IsHigherPriority(const FGroup& SelfGroup, const FMember& Self, const FGroup& OtherGroup, const FMember& Other) const
{
	// P8: an armored vehicle always outranks infantry (vehicles have priority; people yield).
	const bool bSelfVehicle = IsArmoredVehicleActor(Self.Actor.Get());
	const bool bOtherVehicle = IsArmoredVehicleActor(Other.Actor.Get());
	if (bSelfVehicle != bOtherVehicle)
	{
		return bOtherVehicle;
	}
	const uint64 SelfSequence = SelfGroup.Active.IsSet() ? SelfGroup.Active->Sequence : MAX_uint64;
	const uint64 OtherSequence = OtherGroup.Active.IsSet() ? OtherGroup.Active->Sequence : MAX_uint64;
	if (SelfSequence != OtherSequence)
	{
		return OtherSequence < SelfSequence;
	}
	return Other.PriorityRank < Self.PriorityRank;
}

bool URTSSquadMovementSubsystem::AdvanceMember(FMember& Member, const FGroup& SelfGroup, float Speed, float DeltaTime)
{
	AActor* Actor = Member.Actor.Get();
	check(Actor && Member.Slot.IsSet() && Member.Path.IsValidIndex(Member.Waypoint));
	bool bTurnedThisCall = false;
	ON_SCOPE_EXIT
	{
		if (!bTurnedThisCall && Member.bTurnActive && !Member.bPendingFace)
		{
			TurnTelemetryEnd(Member, Actor, TEXT("stop"));
		}
	};
	if (RTSNavLab::OrcaEnabled(GetWorld()))
	{
		RTSNavLab::CountOrcaMemberCall(GetWorld());
	}
	const TPair<FName, FName>* SelfMembership = Membership.Find(Actor);
	const bool bMode3ReplacedFallback = SelfMembership && SelfGroup.Active.IsSet()
		&& RTSNavLab::IsMode3ReplacedFallback(GetWorld(), SelfMembership->Key, SelfGroup.Active->Sequence);
	const FVector From = Actor->GetActorLocation();
	Member.bCoordinatedWait = false;
	if (Member.bHasCorridorPrev && DeltaTime > 0.0f)
	{
		const FVector Velocity = (From - Member.CorridorPrev) / FMath::Max(DeltaTime, 0.001f);
		Member.CorridorVel = FMath::Lerp(Member.CorridorVel, Velocity, FMath::Clamp(DeltaTime * 9.0f, 0.0f, 1.0f));
	}
	Member.CorridorPrev = From;
	Member.bHasCorridorPrev = true;
	if (FVector::DistSquared2D(From, *Member.Slot) <= FMath::Square(ArrivalDistance)
		&& FMath::Abs(From.Z - Member.Slot->Z) <= FRTSFormationPlanner::MaxStep)
	{
		Member.Waypoint = Member.Path.Num();
		Member.bArrived = true;
		Member.BestDistance = TNumericLimits<double>::Max();
		Member.BlockedSeconds = Member.SideSeconds = 0;
		if (!Member.bPendingFace)
		{
			TurnTelemetryEnd(Member, Actor, TEXT("arrived"));
		}
		return true;
	}
	UWorld& World = *GetWorld();
	FP8HullList P8Hulls;
	P8CollectVehicleHulls(Squads, P8Hulls);
	const bool bP8HasVehicles = !P8Hulls.IsEmpty();
	FRTSFormationQuery P8InfQuery;
	if (bP8HasVehicles)
	{
		P8InfQuery = P8MakeInfantryVehicleQuery(P8Hulls);
	}
	const auto P8CanStep = [&](const FVector& A, const FVector& B) -> bool
	{
		return bP8HasVehicles ? FRTSFormationPlanner::CanStep(World, A, B, P8InfQuery) : FRTSFormationPlanner::CanStep(World, A, B);
	};
	const auto P8IsClear = [&](const FVector& P) -> bool
	{
		return bP8HasVehicles ? FRTSFormationPlanner::IsClear(World, P, P8InfQuery) : FRTSFormationPlanner::IsClear(World, P);
	};
	static TMap<TWeakObjectPtr<AActor>, float> DetourHoldMap;
	float& DetourHold = DetourHoldMap.FindOrAdd(Actor);
	DetourHold = FMath::Max(0.0f, DetourHold - DeltaTime);
	TArray<FVector, TInlineAllocator<24>> ArrivedPositions;
	TArray<FVector, TInlineAllocator<24>> AvoidObstacles;
	TArray<FVector, TInlineAllocator<18>> AvoidSlots;
	for (const auto& Pair : Membership)
	{
		const AActor* Other = Pair.Key.Get();
		if (!Other || Other == Actor)
		{
			continue;
		}
		const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
		const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(Pair.Value.Value) : nullptr;
		if (OtherMember)
		{
			const FVector Position = Other->GetActorLocation();
			const bool bStandby = OtherGroup && !OtherGroup->Active.IsSet();
			const bool bHolding = OtherGroup && OtherGroup->Active.IsSet() && OtherGroup->Active->Type == ERTSSquadOrderType::HoldPosition;
			if (OtherMember->bArrived || bStandby || bHolding)
			{
				ArrivedPositions.Add(Position);
				AvoidObstacles.Add(Position);
			}
			else if (OtherMember->BlockedSeconds >= 0.2f
				|| (OtherGroup && OtherGroup->Active.IsSet() && !IsHigherPriority(SelfGroup, Member, *OtherGroup, *OtherMember)))
			{
				AvoidObstacles.Add(Position);
			}
			if (OtherMember->Slot.IsSet() && Member.Slot.IsSet()
				&& FVector::DistSquared2D(*OtherMember->Slot, *Member.Slot) > FMath::Square(ArrivalDistance * 2.0))
			{
				AvoidSlots.Add(*OtherMember->Slot);
			}
		}
	}
	// An intermediate waypoint sitting inside an arrived member's separation bubble can never be reached.
	while (Member.Path.IsValidIndex(Member.Waypoint) && Member.Waypoint + 1 < Member.Path.Num())
	{
		const FVector Waypoint = Member.Path[Member.Waypoint];
		const bool bPinched = ArrivedPositions.ContainsByPredicate([&](const FVector& Position)
		{
			return FVector::DistSquared2D(Position, Waypoint) < FMath::Square(BodySeparation - ArrivalDistance);
		});
		if (!bPinched)
		{
			break;
		}
		++Member.Waypoint;
		Member.BestDistance = TNumericLimits<double>::Max();
		Member.BlockedSeconds = Member.SideSeconds = 0;
	}
	// Skip intermediate waypoints already passed along the leg to the next point (e.g. a merge point behind us).
	while (Member.Path.IsValidIndex(Member.Waypoint) && Member.Waypoint + 1 < Member.Path.Num())
	{
		const FVector Waypoint = Member.Path[Member.Waypoint];
		const FVector Next = Member.Path[Member.Waypoint + 1];
		const FVector Segment = (Next - Waypoint) * FVector(1, 1, 0);
		const double SegmentLength = Segment.Size();
		const double Projected = SegmentLength > 0.0
			? FVector::DotProduct((From - Waypoint) * FVector(1, 1, 0), Segment / SegmentLength)
			: 0.0;
		if (Projected < 0.0 && FVector::DistSquared2D(From, Waypoint) > FMath::Square(ArrivalDistance))
		{
			break;
		}
		++Member.Waypoint;
		Member.BestDistance = TNumericLimits<double>::Max();
		Member.BlockedSeconds = Member.SideSeconds = 0;
	}
	const FVector Delta = (Member.Path[Member.Waypoint] - From) * FVector(1, 1, 0);
	const double Distance = Delta.Size();
	if (Distance <= ArrivalDistance && FMath::Abs(From.Z - Member.Path[Member.Waypoint].Z) <= FRTSFormationPlanner::MaxStep)
	{
		++Member.Waypoint;
		Member.bArrived = !Member.Path.IsValidIndex(Member.Waypoint);
		Member.BestDistance = TNumericLimits<double>::Max();
		Member.BlockedSeconds = Member.SideSeconds = 0;
		if (Member.bArrived && !Member.bPendingFace)
		{
			TurnTelemetryEnd(Member, Actor, TEXT("arrived"));
		}
		return true;
	}
	Member.BlockedSeconds += DeltaTime;
	if (Distance < Member.BestDistance - 6.0)
	{
		Member.BestDistance = Distance;
		Member.BlockedSeconds = 0;
	}
	const FVector Forward = Delta.GetSafeNormal();
	const FVector Right(-Forward.Y, Forward.X, 0);
	Member.Heading = Forward;
	const double Step = FMath::Min(Distance, Speed * FMath::Min(DeltaTime, MaxSimulationStep));
	const FName SelfGroupKey = SelfMembership ? SelfMembership->Key : NAME_None;
	const FName SelfMemberKey = SelfMembership ? SelfMembership->Value : NAME_None;
	bool bBlockedByObstacle = false;
	bool bBlockedByMoving = false;
	bool bBlockedByStatic = false;
	const auto TryMoveDelta = [&](const FVector& Delta, const FVector& Direction)
	{
		bBlockedByObstacle = false;
		bBlockedByMoving = false;
		bBlockedByStatic = false;
		FVector Next = From + Delta;
		if (!FRTSFormationPlanner::ProjectGround(World, Next, FRTSFormationPlanner::MaxStep, Next)
			|| !FRTSFormationPlanner::CanStep(World, From, Next))
		{
			bBlockedByStatic = true;
			return false;
		}
		if (bP8HasVehicles)
		{
			// Vehicles are movable walls: hull rectangle (with yaw) plus the 130 cm body radius and 10 cm margin.
			for (const FP8VehicleHull& Hull : P8Hulls)
			{
				const double CurDist = P8PointSignedDistanceToRect2D(From, Hull.Center, Hull.YawDeg, P8HullHalfLength, P8HullHalfWidth);
				const double NewDist = P8PointSignedDistanceToRect2D(Next, Hull.Center, Hull.YawDeg, P8HullHalfLength, P8HullHalfWidth);
				if (NewDist < P8InfantryHullClearance && NewDist <= CurDist + 1e-6)
				{
					bBlockedByObstacle = true;
					if (P8MoveLogAllowed(&World, Actor, 1.5))
					{
						P8MoveLog(&World, FString::Printf(TEXT("[P8Move] infantry yield group=%s member=%s pos=(%.0f,%.0f) hullClear=%.0f"),
							SelfMembership ? *SelfMembership->Key.ToString() : TEXT("-"), SelfMembership ? *SelfMembership->Value.ToString() : *Actor->GetName(), From.X, From.Y, CurDist));
					}
					return false;
				}
			}
		}
		for (const auto& Pair : Membership)
		{
			const AActor* Other = Pair.Key.Get();
			if (!Other || Other == Actor || IsArmoredVehicleActor(Other))
			{
				continue;
			}
			const FVector Position = Other->GetActorLocation();
			if (FMath::Abs(Position.Z - Next.Z) > 140.0)
			{
				continue;
			}
			const double Current = FVector::DistSquared2D(From, Position);
			const double Limit = FMath::Square(SteeringSeparation);
			const double NewDistance = FVector::DistSquared2D(Next, Position);
			if (NewDistance < Limit && NewDistance <= Current)
			{
				const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
				const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(Pair.Value.Value) : nullptr;
				const bool bHigherMoving = OtherMember && OtherGroup && OtherGroup->Active.IsSet() && !OtherMember->bArrived
					&& IsHigherPriority(SelfGroup, Member, *OtherGroup, *OtherMember);
				if (bHigherMoving)
				{
					bBlockedByMoving = true;
				}
				else
				{
					bBlockedByObstacle = true;
				}
				return false;
			}
		}
		bool bTurned = false;
		const bool bAdopted = ApplyInfantryMoveWithTurn(Actor, Member, SelfGroupKey, SelfMemberKey, From, Next, Direction, DeltaTime, bTurned);
		if (bAdopted && bTurned)
		{
			bTurnedThisCall = true;
		}
		return bAdopted;
	};
	const auto TryStep = [&](const FVector& Direction)
	{
		return TryMoveDelta(Direction * Step, Direction);
	};
	const auto DiagBranch = [&](const TCHAR* Tag)
	{
		if (Member.BlockedSeconds < 3.0f)
		{
			return;
		}
		static TMap<TWeakObjectPtr<AActor>, double> DiagLast;
		const double Now = FPlatformTime::Seconds();
		double& Last = DiagLast.FindOrAdd(Actor);
		if (Last != 0.0)
		{
			return;
		}
		Last = FPlatformTime::Seconds();
		UE_LOG(LogRTSSquadMovement, Warning, TEXT("DIAG branch=%s Actor=%s Pos=%s wp=%s Fwd=%s blocked=%.2f rank=%d blockMove=%d blockObs=%d blockStat=%d"),
			Tag, *Actor->GetName(), *From.ToCompactString(), Member.Path.IsValidIndex(Member.Waypoint) ? *Member.Path[Member.Waypoint].ToCompactString() : TEXT("-"),
			*Forward.ToCompactString(), Member.BlockedSeconds, Member.PriorityRank, bBlockedByMoving ? 1 : 0, bBlockedByObstacle ? 1 : 0, bBlockedByStatic ? 1 : 0);
	};
	{
		bool bHasHigherThreat = false;
		FVector HigherPos = FVector::ZeroVector;
		FVector HigherHeading = FVector::ForwardVector;
		double HigherDist = 1.e9;
		for (const auto& Pair : Membership)
		{
			const AActor* Other = Pair.Key.Get();
			if (!Other || Other == Actor)
			{
				continue;
			}
			const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
			const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(Pair.Value.Value) : nullptr;
			if (!OtherMember || !OtherGroup || !OtherGroup->Active.IsSet() || OtherMember->bArrived || !OtherMember->Slot.IsSet())
			{
				continue;
			}
			if (!IsHigherPriority(SelfGroup, Member, *OtherGroup, *OtherMember))
			{
				continue;
			}
			const FVector OtherPos = Other->GetActorLocation();
			if (FMath::Abs(OtherPos.Z - From.Z) > 140.0)
			{
				continue;
			}
			const double NeighborDistance = FVector::Dist2D(From, OtherPos);
			const double P8NeighborLimit = IsArmoredVehicleActor(Other) ? (P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 60.0) : (BodySeparation + 70.0);
			if (NeighborDistance > P8NeighborLimit || NeighborDistance >= HigherDist)
			{
				continue;
			}
			FVector OtherHeading = OtherMember->Heading.GetSafeNormal2D();
			if (OtherHeading.IsNearlyZero())
			{
				OtherHeading = Other->GetActorForwardVector().GetSafeNormal2D();
			}
			if (OtherHeading.IsNearlyZero())
			{
				continue;
			}
			const FVector Relative = (From - OtherPos) * FVector(1, 1, 0);
			const double Lateral = FMath::Abs(FVector::DotProduct(Relative, FVector(-OtherHeading.Y, OtherHeading.X, 0)));
			const bool bAheadInLane = FVector::DotProduct(Relative.GetSafeNormal(), OtherHeading) > 0.15;
			const bool bSameLaneConvoy = FVector::DotProduct(Forward, OtherHeading) > 0.65 && Lateral <= 120.0;
			if (bAheadInLane && !bSameLaneConvoy)
			{
				bHasHigherThreat = true;
				HigherPos = OtherPos;
				HigherHeading = OtherHeading;
				HigherDist = NeighborDistance;
			}
		}
		if (bHasHigherThreat)
		{
			FVector Away = (From - HigherPos) * FVector(1, 1, 0);
			if (Away.IsNearlyZero())
			{
				Away = -HigherHeading;
			}
			Away = Away.GetSafeNormal();
			const double YieldAngles[] = {0.0, 25.0, -25.0, 50.0, -50.0, 75.0, -75.0, 100.0, -100.0, 125.0, -125.0, 150.0, -150.0, 180.0};
			for (double Angle : YieldAngles)
			{
				if (TryStep(Away.RotateAngleAxis(Angle, FVector::UpVector)))
				{
					Member.SideSeconds = 0.34f;
					Member.bCoordinatedWait = true;
					return true;
				}
			}
		}
	}
	if (RTSNavLab::OrcaEnabled(&World))
	{
		const int32 NavMode = RTSNavLab::GetMode(&World);
		if (NavMode == 2)
		{
			const double SubstepDt = FMath::Max(static_cast<double>(DeltaTime), 1e-4);
			const double PreferredSpeed = Step / SubstepDt;
			const FVector PreferredVel2D(Forward.X * PreferredSpeed, Forward.Y * PreferredSpeed, 0.0);
			FVector SnapshotPos, SnapshotVel;
			if (!RTSNavLab::SnapshotOf(&World, Actor, SnapshotPos, SnapshotVel))
			{
				RTSNavLab::CountOrcaBypassNoSnapshot(&World);
			}
			else if (PreferredSpeed <= 1e-3)
			{
				RTSNavLab::CountOrcaBypassZeroPref(&World);
			}
			else
			{
				TArray<RTSNavLab::FOrcaNeighbor> Neighbors;
				for (const auto& Pair : Membership)
				{
					const AActor* Other = Pair.Key.Get();
					if (!Other || Other == Actor)
					{
						continue;
					}
					// P8: infantry never run reciprocal ORCA against armored vehicles; hulls are a hard wall.
					if (IsArmoredVehicleActor(Other))
					{
						continue;
					}
					FVector OtherPos, OtherVel;
					if (!RTSNavLab::SnapshotOf(&World, Other, OtherPos, OtherVel))
					{
						continue;
					}
					if (FMath::Abs(OtherPos.Z - From.Z) > 140.0)
					{
						continue;
					}
					const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
					const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(Pair.Value.Value) : nullptr;
					bool bStaticNonYielding = true;
					if (OtherGroup && OtherGroup->Active.IsSet() && OtherGroup->Active->Type != ERTSSquadOrderType::HoldPosition
						&& OtherMember && !OtherMember->bArrived)
					{
						bStaticNonYielding = false;
					}
					RTSNavLab::FOrcaNeighbor Neighbor;
					Neighbor.Pos = OtherPos;
					Neighbor.Vel = bStaticNonYielding ? FVector::ZeroVector : OtherVel;
					Neighbor.Responsibility = bStaticNonYielding ? 1.0 : 0.5;
					Neighbors.Add(Neighbor);
				}
				FVector SolvedVel;
				const RTSNavLab::EOrcaSolveStatus OrcaStatus = RTSNavLab::SolveOrca(&World, From, PreferredVel2D, SubstepDt,
					Neighbors, FRTSFormationPlanner::Radius, 1.0, SolvedVel);
				if (OrcaStatus == RTSNavLab::EOrcaSolveStatus::FeasibleChanged)
				{
					const FVector OrcaDelta(SolvedVel.X * SubstepDt, SolvedVel.Y * SubstepDt, 0.0);
					if (OrcaDelta.SizeSquared2D() < 1e-4)
					{
						RTSNavLab::CountOrcaFallbackZero(&World);
					}
					else
					{
						const FVector MoveDir = OrcaDelta.GetSafeNormal2D();
						if (TryMoveDelta(OrcaDelta, MoveDir))
						{
							RTSNavLab::RecordOrcaApplied(&World, PreferredVel2D, SolvedVel, OrcaDelta, Step);
							return true;
						}
						RTSNavLab::CountOrcaSafetyFallback(&World);
					}
				}
			}
		}
		else if (NavMode == 3 && bMode3ReplacedFallback)
		{
			// Replacement of an active move keeps the original route, yield and precise homing;
			// this order-local fallback never changes the normal V2 ORCA path for other orders.
			RTSNavLab::CountMode3ReplacedAvoidFallback(&World);
		}
		else if (NavMode == 3)
		{
			// Hybrid V2: controlled channels and final slot homing stay on the original channel zipper /
			// precise convergence. ORCA only handles open-ground cross-team collision risk.
			const FExitLane* MyLane = ExitLanes.Find(Actor);
			const bool bControlledChannel = MyLane != nullptr || RTSNavLab::IsNarrowLocation(World, From, Forward);
			const bool bNearSlot = Member.Slot.IsSet()
				&& FVector::DistSquared2D(From, *Member.Slot) <= FMath::Square(BodySeparation * 1.5);
			if (bControlledChannel)
			{
				RTSNavLab::CountMode3Channel(&World);
			}
			else if (bNearSlot)
			{
				RTSNavLab::CountMode3Homing(&World);
			}
			else
			{
				const double SubstepDt = FMath::Max(static_cast<double>(DeltaTime), 1e-4);
				const double PreferredSpeed = Step / SubstepDt;
				const FVector PreferredVel2D(Forward.X * PreferredSpeed, Forward.Y * PreferredSpeed, 0.0);
				FVector SnapshotPos, SnapshotVel;
				if (!RTSNavLab::SnapshotOf(&World, Actor, SnapshotPos, SnapshotVel))
				{
					RTSNavLab::CountOrcaBypassNoSnapshot(&World);
				}
				else if (PreferredSpeed <= 1e-3)
				{
					RTSNavLab::CountOrcaBypassZeroPref(&World);
				}
				else
				{
					const double Horizon = 1.0;
					const double Combined = FMath::Max(2.0 * FRTSFormationPlanner::Radius, 1.0);
					const double CombinedSq = Combined * Combined;
					const FVector SelfDir = Forward.GetSafeNormal2D();
					const FVector SelfSide(-SelfDir.Y, SelfDir.X, 0.0);
					TArray<RTSNavLab::FOrcaNeighbor> Neighbors;
					for (const auto& Pair : Membership)
					{
						const AActor* Other = Pair.Key.Get();
						if (!Other || Other == Actor)
						{
							continue;
						}
						// P8: infantry never run reciprocal ORCA against armored vehicles; hulls are a hard wall.
						if (IsArmoredVehicleActor(Other))
						{
							continue;
						}
						const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
						if (!OtherGroup || OtherGroup == &SelfGroup)
						{
							continue;
						}
						const FMember* OtherMember = OtherGroup->Members.Find(Pair.Value.Value);
						if (!OtherGroup->Active.IsSet() || OtherGroup->Active->Type == ERTSSquadOrderType::HoldPosition
							|| !OtherMember || OtherMember->bArrived)
						{
							continue;
						}
						FVector OtherPos, OtherVel;
						if (!RTSNavLab::SnapshotOf(&World, Other, OtherPos, OtherVel))
						{
							continue;
						}
						if (FMath::Abs(OtherPos.Z - From.Z) > 140.0)
						{
							continue;
						}
						// Stationary neighbours stay with the original hard safety / obstacle avoidance;
						// they never force full ORCA responsibility and cannot stall the solve.
						if (OtherVel.SizeSquared2D() <= 1.0)
						{
							continue;
						}
						const FVector RelPos = (OtherPos - From) * FVector(1, 1, 0);
						const FVector OtherDir = OtherVel.GetSafeNormal2D();
						const double DirDot = FVector::DotProduct(SelfDir, OtherDir);
						const double Lateral = FMath::Abs(FVector::DotProduct(RelPos, SelfSide));
						// Same-direction lane following is handled by the original column/yield logic.
						if (DirDot > 0.65 && Lateral <= BodySeparation)
						{
							continue;
						}
						// Linear relative-motion closest approach inside the finite horizon; moving-away
						// pairs have their minimum at t=0 and are filtered out here as well.
						const FVector RelVel = OtherVel - PreferredVel2D;
						const double RelVelSq = RelVel.SizeSquared2D();
						double T = 0.0;
						if (RelVelSq > 1e-9)
						{
							T = FMath::Clamp(-FVector::DotProduct(RelPos, RelVel) / RelVelSq, 0.0, Horizon);
						}
						const FVector Closest = RelPos + RelVel * T;
						if (Closest.SizeSquared2D() >= CombinedSq)
						{
							continue;
						}
						RTSNavLab::FOrcaNeighbor Neighbor;
						Neighbor.Pos = OtherPos;
						Neighbor.Vel = OtherVel;
						Neighbor.Responsibility = 0.5;
						Neighbors.Add(Neighbor);
					}
					if (Neighbors.IsEmpty())
					{
						RTSNavLab::CountMode3NoRisk(&World);
					}
					else
					{
						RTSNavLab::CountMode3OrcaSolve(&World);
						FVector SolvedVel;
						const RTSNavLab::EOrcaSolveStatus OrcaStatus = RTSNavLab::SolveOrca(&World, From, PreferredVel2D, SubstepDt,
							Neighbors, FRTSFormationPlanner::Radius, Horizon, SolvedVel);
						if (OrcaStatus == RTSNavLab::EOrcaSolveStatus::FeasibleChanged)
						{
							RTSNavLab::CountMode3OrcaChanged(&World);
							const FVector OrcaDelta(SolvedVel.X * SubstepDt, SolvedVel.Y * SubstepDt, 0.0);
							if (OrcaDelta.SizeSquared2D() < 1e-4)
							{
								RTSNavLab::CountOrcaFallbackZero(&World);
								RTSNavLab::CountMode3OrcaFallback(&World);
							}
							else
							{
								const FVector MoveDir = OrcaDelta.GetSafeNormal2D();
								const FVector BeforeLocation = Actor->GetActorLocation();
								if (TryMoveDelta(OrcaDelta, MoveDir))
								{
									const FVector AfterLocation = Actor->GetActorLocation();
									const double MeasuredDisp = FVector::Dist2D(BeforeLocation, AfterLocation);
									RTSNavLab::RecordOrcaApplied(&World, PreferredVel2D, SolvedVel, OrcaDelta, Step);
									RTSNavLab::RecordMode3OrcaApplied(&World, MeasuredDisp, OrcaDelta.Size2D());
									return true;
								}
								RTSNavLab::CountOrcaSafetyFallback(&World);
								RTSNavLab::CountMode3OrcaFallback(&World);
							}
						}
						else if (OrcaStatus == RTSNavLab::EOrcaSolveStatus::Infeasible)
						{
							RTSNavLab::CountMode3OrcaInfeasible(&World);
							RTSNavLab::CountMode3OrcaFallback(&World);
						}
						else
						{
							RTSNavLab::CountMode3OrcaUnchanged(&World);
						}
					}
				}
			}
		}
	}
	if (TryStep(Forward))
	{
		return true;
	}
	if (bBlockedByMoving)
	{
		if (const FExitLane* MyLane = ExitLanes.Find(Actor))
		{
			if (MyLane->bMerge)
			{
				Member.bCoordinatedWait = true;
				return true;
			}
		}
	}
	// Higher-priority moving neighbours have right of way: same-lane followers wait in column,
	// conflicting cross/oncoming members step out of the higher-priority lane.
	{
		bool bWaitBehindLeader = false;
		bool bConflict = false;
		double ConflictDistance = 1.e9;
		FVector ConflictPosition = FVector::ZeroVector;
		FVector ConflictHeading = FVector::ForwardVector;
		for (const auto& Pair : Membership)
		{
			const AActor* Other = Pair.Key.Get();
			if (!Other || Other == Actor)
			{
				continue;
			}
			const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
			const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(Pair.Value.Value) : nullptr;
			if (!OtherGroup || !OtherMember || !OtherGroup->Active.IsSet() || OtherMember->bArrived || !OtherMember->Slot.IsSet())
			{
				continue;
			}
			const FVector OtherPosition = Other->GetActorLocation();
			if (FMath::Abs(OtherPosition.Z - From.Z) > 140.0)
			{
				continue;
			}
			const double NeighborDistance = FVector::Dist2D(From, OtherPosition);
			const bool bP8OtherVehicle = IsArmoredVehicleActor(Other);
			const double P8ConflictLimit = bP8OtherVehicle ? (P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 60.0) : (SteeringSeparation + 70.0);
			if (NeighborDistance > P8ConflictLimit || !IsHigherPriority(SelfGroup, Member, *OtherGroup, *OtherMember))
			{
				continue;
			}
			FVector OtherHeading = OtherMember->Heading.GetSafeNormal2D();
			if (OtherHeading.IsNearlyZero())
			{
				OtherHeading = Other->GetActorForwardVector().GetSafeNormal2D();
			}
			if (OtherHeading.IsNearlyZero())
			{
				continue;
			}
			// P8: an approaching vehicle never becomes a same-lane leader to queue behind; step out of its lane sideways.
			if (bP8OtherVehicle)
			{
				if (NeighborDistance < ConflictDistance)
				{
					bConflict = true;
					ConflictDistance = NeighborDistance;
					ConflictPosition = OtherPosition;
					ConflictHeading = OtherHeading;
				}
				continue;
			}
			const FVector ToOther = (OtherPosition - From) * FVector(1, 1, 0);
			const double TowardsOther = ToOther.IsNearlyZero() ? 0.0 : FVector::DotProduct(ToOther.GetSafeNormal(), Forward);
			const double LateralOffset = FMath::Abs(FVector::DotProduct(ToOther, Right));
			// Same-lane queuing only when the higher-priority member is genuinely ahead, not beside us at a merge.
			if (FVector::DotProduct(Forward, OtherHeading) > 0.45 && LateralOffset <= 150.0 && TowardsOther > 0.45)
			{
				if (NeighborDistance < SteeringSeparation + 20.0)
				{
					bWaitBehindLeader = true;
					break;
				}
			}
			else
			{
				// Same lane leader ahead with clearance, or a side-by-side/oncoming neighbour: treat as conflict.
				if (TowardsOther <= 0.45 && FVector::DotProduct(Forward, OtherHeading) > 0.45 && LateralOffset <= 150.0)
				{
					continue;
				}
				if (NeighborDistance < ConflictDistance)
				{
					bConflict = true;
					ConflictDistance = NeighborDistance;
					ConflictPosition = OtherPosition;
					ConflictHeading = OtherHeading;
				}
			}
		}
		if (bWaitBehindLeader)
		{
			DiagBranch(TEXT("WaitLeader"));
			Member.bCoordinatedWait = true;
			return true;
		}
		if (bConflict)
		{
			const FVector LaneSide(-ConflictHeading.Y, ConflictHeading.X, 0);
			const double Lateral = FVector::DotProduct((From - ConflictPosition) * FVector(1, 1, 0), LaneSide);
			const int32 FirstSide = Lateral >= 0.0 ? 1 : -1;
			const double SweepAngles[] = {0.0, 25.0, -25.0, 50.0, -50.0};
			const double VehicleSweepAngles[] = {0.0, 25.0, -25.0, 50.0, -50.0, 75.0, -75.0, 100.0, -100.0};
			const bool bConflictVehicle = P8Hulls.ContainsByPredicate([&](const FP8VehicleHull& Hull)
			{
				return FVector::DistSquared2D(Hull.Center, ConflictPosition) < 1.0;
			});
			const int32 SweepCount = bConflictVehicle ? UE_ARRAY_COUNT(VehicleSweepAngles) : UE_ARRAY_COUNT(SweepAngles);
			for (int32 SideSign : {FirstSide, -FirstSide})
			{
				for (int32 AngleIndex = 0; AngleIndex < SweepCount; ++AngleIndex)
				{
					const double Angle = bConflictVehicle ? VehicleSweepAngles[AngleIndex] : SweepAngles[AngleIndex];
					const FVector Direction = (LaneSide * SideSign).RotateAngleAxis(Angle, FVector::UpVector);
					if (TryStep(Direction))
					{
						Member.bCoordinatedWait = true;
						return true;
					}
				}
			}
			Member.bCoordinatedWait = true;
			DiagBranch(TEXT("ConflictWait"));
			return true;
		}
	}
	const bool bForwardBlockedByMoving = bBlockedByMoving;
	const bool bForwardBlockedByStatic = bBlockedByStatic;
	const bool bArrivedNearby = AvoidObstacles.ContainsByPredicate([&](const FVector& Position)
	{
		return FVector::DistSquared2D(From, Position) <= FMath::Square(BodySeparation + 240.0);
	});
	if (bArrivedNearby && !bForwardBlockedByMoving)
	{
		// Route around blocking members with a validated local detour instead of oscillating in a pocket.
		const auto RouteValid = [&](const FVector& A, const FVector& B) -> bool
		{
			const double Length = FVector::Dist2D(A, B);
			const int32 Samples = FMath::Max(1, FMath::CeilToInt(Length / 40.0));
			FVector Previous = A;
			for (int32 I = 1; I <= Samples; ++I)
			{
				FVector Point = FMath::Lerp(A, B, static_cast<double>(I) / Samples);
				if (!FRTSFormationPlanner::ProjectGround(World, Point, FRTSFormationPlanner::MaxStep, Point)
					|| !P8CanStep(Previous, Point))
				{
					return false;
				}
				for (const FVector& Position : AvoidObstacles)
				{
					if (FVector::DistSquared2D(Point, Position) < FMath::Square(BodySeparation - 1.0))
					{
						return false;
					}
				}
				Previous = Point;
			}
			return true;
		};
		if (bBlockedByObstacle && DetourHold <= 0.0f && Member.Path.IsValidIndex(Member.Waypoint))
		{
			DetourHold = 0.12f;
			const FVector Goal = Member.Path[Member.Waypoint];
			const FVector Axis = (Goal - From) * FVector(1, 1, 0);
			const double AxisLength = Axis.Size();
			if (AxisLength > ArrivalDistance)
			{
				const FVector F = Axis / AxisLength;
				const FVector R(-F.Y, F.X, 0);
				TArray<FVector> Nodes;
				Nodes.Add(From);
				Nodes.Add(Goal);
				// Escape points around the current position let a member back out of a cusp between blocking members.
				for (int32 Angle = 0; Angle < 360; Angle += 30)
				{
					const double Radians = FMath::DegreesToRadians(static_cast<double>(Angle));
					FVector Point = From + FVector(FMath::Cos(Radians), FMath::Sin(Radians), 0) * (BodySeparation * 0.75);
					if (!FRTSFormationPlanner::ProjectGround(World, Point, 48.0, Point) || !P8IsClear(Point)
						|| AvoidObstacles.ContainsByPredicate([&](const FVector& Other)
						{
							return FVector::DistSquared2D(Point, Other) < FMath::Square(BodySeparation - 0.5);
						}))
					{
						continue;
					}
					Nodes.Add(Point);
				}
				for (const FVector& Position : AvoidObstacles)
				{
					const FVector Relative = (Position - From) * FVector(1, 1, 0);
					const double Along = FVector::DotProduct(Relative, F);
					if (Along < -BodySeparation - 120.0 || Along > AxisLength + 400.0
						|| FMath::Abs(FVector::DotProduct(Relative, R)) > BodySeparation + 700.0)
					{
						continue;
					}
					for (int32 Angle = 0; Angle < 360; Angle += 30)
					{
						const double Radians = FMath::DegreesToRadians(static_cast<double>(Angle));
						const bool bVehicleCenter = P8Hulls.ContainsByPredicate([&](const FP8VehicleHull& Hull)
						{
							return FVector::DistSquared2D(Hull.Center, Position) < 1.0;
						});
						const double NodeRadius = bVehicleCenter ? (P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 12.0) : (BodySeparation + 12.0);
						FVector Point = Position + FVector(FMath::Cos(Radians), FMath::Sin(Radians), 0) * NodeRadius;
						if (!FRTSFormationPlanner::ProjectGround(World, Point, 48.0, Point) || !P8IsClear(Point))
						{
							continue;
						}
						const bool bOverlaps = AvoidObstacles.ContainsByPredicate([&](const FVector& Other)
						{
							return FVector::DistSquared2D(Point, Other) < FMath::Square(BodySeparation + 2.0);
						});
						if (!bOverlaps)
						{
							Nodes.Add(Point);
						}
					}
				}
				const int32 NodeCount = Nodes.Num();
				TArray<double, TInlineAllocator<64>> Best;
				TArray<int32, TInlineAllocator<64>> PreviousNode;
				TArray<bool, TInlineAllocator<64>> Done;
				Best.Init(TNumericLimits<double>::Max(), NodeCount);
				PreviousNode.Init(-1, NodeCount);
				Done.Init(false, NodeCount);
				Best[0] = 0;
				for (int32 Iteration = 0; Iteration < NodeCount; ++Iteration)
				{
					int32 Current = -1;
					for (int32 Index = 0; Index < NodeCount; ++Index)
					{
						if (!Done[Index] && (Current < 0 || Best[Index] < Best[Current]))
						{
							Current = Index;
						}
					}
					if (Current < 0 || Best[Current] == TNumericLimits<double>::Max())
					{
						break;
					}
					Done[Current] = true;
					if (Current == 1)
					{
						break;
					}
					for (int32 Next = 0; Next < NodeCount; ++Next)
					{
						if (Done[Next] || Next == Current)
						{
							continue;
						}
						const FVector A = Nodes[Current];
						const FVector B = Nodes[Next];
						const FVector AB = (B - A) * FVector(1, 1, 0);
						const double ABSquared = AB.SizeSquared();
						double EdgeCost = FVector::Dist2D(A, B);
						for (const FVector& Slot : AvoidSlots)
						{
							const FVector ASlot = (Slot - A) * FVector(1, 1, 0);
							const double Alpha = ABSquared > 0.0 ? FMath::Clamp(FVector::DotProduct(ASlot, AB) / ABSquared, 0.0, 1.0) : 0.0;
							const double Clearance = FVector::Dist2D(A + AB * Alpha, Slot);
							if (Clearance < BodySeparation + 150.0)
							{
								EdgeCost += (BodySeparation + 150.0 - Clearance) * 20.0;
							}
						}
						const double Candidate = Best[Current] + EdgeCost;
						if (Candidate >= Best[Next] || !RouteValid(A, B))
						{
							continue;
						}
						Best[Next] = Candidate;
						PreviousNode[Next] = Current;
					}
				}
				if (PreviousNode[1] >= 0)
				{
					TArray<FVector> NewPath;
					for (int32 Node = 1; Node != 0; Node = PreviousNode[Node])
					{
						NewPath.Insert(Nodes[Node], 0);
					}
					for (int32 I = Member.Waypoint + 1; I < Member.Path.Num(); ++I)
					{
						NewPath.Add(Member.Path[I]);
					}
								if (RTSNavLab::NavEnabled(&World) && !bMode3ReplacedFallback) { RTSNavLab::CountNavBypassLocalDetour(&World); }
								Member.Path = MoveTemp(NewPath);
					Member.Waypoint = 0;
					Member.BestDistance = TNumericLimits<double>::Max();
					Member.SideSeconds = 0;
					return false;
				}
			}
		}
	}
	else if (Member.SideSeconds <= 0 && !bForwardBlockedByMoving && TryStep(Forward))
	{
		return true;
	}
	const int32 Preferred = Member.Side ? Member.Side : 1;
	if (!bForwardBlockedByMoving)
	{
		const double FanAngles[] = {30.0, 55.0, 80.0, 105.0, 130.0, 155.0, 180.0};
		for (double Angle : FanAngles)
		{
			const double Radians = FMath::DegreesToRadians(Angle);
			const double Cos = FMath::Cos(Radians);
			const double Sin = FMath::Sin(Radians);
			for (int32 Side : {Preferred, -Preferred})
			{
				if (TryStep(Forward * Cos + Right * (Side * Sin)))
				{
					Member.SideSeconds = Side != Member.Side || Member.SideSeconds <= 0 ? 0.34f : Member.SideSeconds - DeltaTime;
					Member.Side = Side;
					return true;
				}
			}
		}
	}
	// Lower-priority members yield space to a higher-priority neighbour instead of pushing into a deadlock.
	FVector YieldBlocker = FVector::ZeroVector;
	bool bHasHigherBlocker = false;
	if (Member.Slot.IsSet())
	{
		const double SelfRank = FVector::DistSquared2D(From, *Member.Slot);
		double Nearest = 1.e9;
		for (const auto& Pair : Membership)
		{
			const AActor* Other = Pair.Key.Get();
			if (!Other || Other == Actor)
			{
				continue;
			}
			const FVector Position = Other->GetActorLocation();
			if (FMath::Abs(Position.Z - From.Z) > 140.0)
			{
				continue;
			}
			const double NeighborDistance = FVector::Dist2D(From, Position);
			const double P8YieldLimit = IsArmoredVehicleActor(Other) ? (P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 80.0) : (BodySeparation + 120.0);
			if (NeighborDistance > P8YieldLimit || NeighborDistance >= Nearest)
			{
				continue;
			}
			const FGroup* OtherGroup = Squads.Find(Pair.Value.Key);
			const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(Pair.Value.Value) : nullptr;
			if (!OtherMember)
			{
				continue;
			}
			bool bOtherHigher = OtherMember->bArrived || !OtherGroup->Active.IsSet() || !OtherMember->Slot.IsSet();
			if (!bOtherHigher && OtherGroup->Active.IsSet() && OtherMember->Slot.IsSet())
			{
				bOtherHigher = IsHigherPriority(SelfGroup, Member, *OtherGroup, *OtherMember);
			}
			if (bOtherHigher)
			{
				bHasHigherBlocker = true;
				Nearest = NeighborDistance;
				YieldBlocker = Position;
			}
		}
	}
	if (bHasHigherBlocker)
	{
		FVector Away = (From - YieldBlocker) * FVector(1, 1, 0);
		Away = Away.GetSafeNormal();
		if (Away.IsNearlyZero())
		{
			Away = -Forward;
		}
		const double YieldOffsets[] = {0.0, 35.0, -35.0, 70.0, -70.0, 110.0, -110.0, 180.0};
		// Back out along the approach lane first so a yielding member does not get pushed sideways into walls.
		for (double Offset : YieldOffsets)
		{
			const double Radians = FMath::DegreesToRadians(Offset);
			const double Cos = FMath::Cos(Radians);
			const double Sin = FMath::Sin(Radians);
			const FVector Cross(-Forward.Y, Forward.X, 0);
			if (TryStep(-Forward * Cos + Cross * Sin))
			{
				Member.SideSeconds = 0.34f;
				Member.bCoordinatedWait = true;
				return true;
			}
		}
		for (double Offset : YieldOffsets)
		{
			const double Radians = FMath::DegreesToRadians(Offset);
			const double Cos = FMath::Cos(Radians);
			const double Sin = FMath::Sin(Radians);
			const FVector Cross(-Away.Y, Away.X, 0);
			if (TryStep(Away * Cos + Cross * Sin))
			{
				Member.SideSeconds = 0.34f;
				Member.bCoordinatedWait = true;
				return true;
			}
		}
	}
	else if ((bForwardBlockedByStatic || bBlockedByStatic) && Member.BlockedSeconds >= 0.25f)
	{
		const double EscapeAngles[] = {120.0, 150.0, 180.0};
		for (double Angle : EscapeAngles)
		{
			const double Radians = FMath::DegreesToRadians(Angle);
			const double Cos = FMath::Cos(Radians);
			const double Sin = FMath::Sin(Radians);
			for (int32 Side : {Preferred, -Preferred})
			{
				if (TryStep(Forward * Cos + Right * (Side * Sin)))
				{
					return true;
				}
			}
		}
	}
	Member.SideSeconds = 0;
	DiagBranch(TEXT("NoStep"));
	return false;
}

void URTSSquadMovementSubsystem::AdvanceStandby(FName Key, FGroup& Group, float DeltaTime)
{
	UWorld* World = GetWorld();
	if (!World || DeltaTime <= 0.0f || Group.Members.IsEmpty())
	{
		return;
	}
	const float SpeedScale = Group.SpeedScale * GetGlobalSquadSpeedScale(this);
	FP8HullList StandbyHulls;
	P8CollectVehicleHulls(Squads, StandbyHulls);
	const bool bStandbyVehicles = !StandbyHulls.IsEmpty();
	struct FCorridor
	{
		FVector Pos = FVector::ZeroVector;
		FVector Dir = FVector::ZeroVector;
		FVector Right = FVector::ZeroVector;
		double Length = 0.0;
		double TriggerLateral = StandbyTriggerLateral;
		double ClearLateral = StandbyClearLateral;
		double BackExtend = BodySeparation * 0.6;
		bool bVehicle = false;
		TWeakObjectPtr<AActor> SourceActor;
	};
	struct FThreat
	{
		bool bHit = false;
		FVector Dir = FVector::ZeroVector;
		FVector Right = FVector::ZeroVector;
		double SignedLateral = 0.0;
		double Along = 0.0;
		double Urgency = 1.e9;
		bool bVehicle = false;
		TWeakObjectPtr<AActor> SourceActor;
	};
	TArray<FCorridor, TInlineAllocator<18>> Corridors;
	for (const TPair<FName, FGroup>& GroupPair : Squads)
	{
		const FGroup& OtherGroup = GroupPair.Value;
		if (!OtherGroup.Active.IsSet() || GroupPair.Key == Key)
		{
			continue;
		}
		for (const TPair<FName, FMember>& MemberPair : OtherGroup.Members)
		{
			const FMember& Other = MemberPair.Value;
			const AActor* OtherActor = Other.Actor.Get();
			if (!OtherActor || Other.bArrived || Other.Path.IsEmpty() || !Other.Path.IsValidIndex(Other.Waypoint))
			{
				continue;
			}
			const FVector P = OtherActor->GetActorLocation();
			FVector Dir = (Other.Path[Other.Waypoint] - P) * FVector(1, 1, 0);
			Dir = Dir.GetSafeNormal();
			if (Other.CorridorVel.Size2D() > 65.0)
			{
				const FVector VelDir = Other.CorridorVel.GetSafeNormal2D();
				Dir = Dir.IsNearlyZero() ? VelDir : (Dir * 0.65 + VelDir * 0.35).GetSafeNormal();
			}
			if (Dir.IsNearlyZero())
			{
				continue;
			}
			const float OtherScale = OtherGroup.SpeedScale * GetGlobalSquadSpeedScale(this);
			const bool bVehicleCorridor = IsArmoredVehicleActor(OtherActor);
			const double Lookahead = FMath::Clamp(static_cast<double>(OtherGroup.Active->Speed * OtherScale) * 1.5 + BodySeparation, 480.0, 1250.0);
			FCorridor Corridor;
			Corridor.Pos = P;
			Corridor.Dir = Dir;
			Corridor.Right = FVector(-Dir.Y, Dir.X, 0);
			Corridor.bVehicle = bVehicleCorridor;
			Corridor.SourceActor = Other.Actor;
			if (bVehicleCorridor)
			{
				if (Other.bTurnActive)
				{
					// Vehicle turning in place: hull corners sweep the 245 cm circle; widen the existing yield corridor to cover it.
					Corridor.Length = Lookahead + P8VehicleBoundingRadius;
					Corridor.TriggerLateral = P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 80.0;
					Corridor.ClearLateral = P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 40.0;
					Corridor.BackExtend = P8VehicleBoundingRadius + FRTSFormationPlanner::Radius + 20.0;
				}
				else
				{
					// Wider lateral corridor for the real hull (half width 147 + soldier radius 130) plus preview length for the hull front.
					Corridor.Length = Lookahead + P8HullHalfLength;
					Corridor.TriggerLateral = P8HullHalfWidth + FRTSFormationPlanner::Radius + 80.0;
					Corridor.ClearLateral = P8HullHalfWidth + FRTSFormationPlanner::Radius + 40.0;
					Corridor.BackExtend = P8HullHalfLength + FRTSFormationPlanner::Radius + 20.0;
				}
			}
			else
			{
				Corridor.Length = Lookahead;
			}
			Corridors.Add(Corridor);
		}
	}
	for (const FName MemberKey : SortedKeys(Group.Members))
	{
		FMember& Member = Group.Members.FindChecked(MemberKey);
		AActor* Actor = Member.Actor.Get();
		if (!Actor)
		{
			continue;
		}
		if (IsArmoredVehicleActor(Actor))
		{
			// Vehicles never take standby yield/return steps at the infantry turn rate; they keep priority and hold position.
			Member.bPendingFace = false;
			if (Member.bTurnActive)
			{
				TurnTelemetryEnd(Member, Actor, TEXT("standby"));
			}
			continue;
		}
		const FVector Pos = Actor->GetActorLocation();
		bool bStandbyTurned = false;
		ON_SCOPE_EXIT
		{
			if (!bStandbyTurned)
			{
				if (Member.bPendingFace)
				{
					AdvancePendingFacing(Member, Actor, Key, MemberKey, DeltaTime);
				}
				if (Member.bTurnActive && !Member.bPendingFace)
				{
					TurnTelemetryEnd(Member, Actor, TEXT("standby"));
				}
			}
		};
		if (!Member.bStandbyInit)
		{
			Member.bStandbyInit = true;
			Member.StandbyHome = Pos;
			Member.StandbyDir = FVector::ZeroVector;
			Member.StandbySide = 0;
			Member.StandbyPhase = 0;
			Member.StandbyHold = 0.0f;
			Member.StandbyCooldown = 0.0f;
			Member.StandbyStuck = 0.0f;
		}
		if (Member.StandbyCooldown > 0.0f)
		{
			Member.StandbyCooldown = FMath::Max(0.0f, Member.StandbyCooldown - DeltaTime);
		}
		const auto FindThreat = [&](const FVector& TestPos) -> FThreat
		{
			FThreat Best;
			for (const FCorridor& C : Corridors)
			{
				if (FMath::Abs(TestPos.Z - C.Pos.Z) > 140.0)
				{
					continue;
				}
				const FVector Rel = (TestPos - C.Pos) * FVector(1, 1, 0);
				const double Along = FVector::DotProduct(Rel, C.Dir);
				if (Along < -C.BackExtend || Along > C.Length)
				{
					continue;
				}
				const double Signed = FVector::DotProduct(Rel, C.Right);
				if (FMath::Abs(Signed) > C.TriggerLateral)
				{
					continue;
				}
				const double Urgency = FMath::Max(0.0, Along) + FMath::Abs(Signed);
				if (!Best.bHit || Urgency < Best.Urgency)
				{
					Best.bHit = true;
					Best.Dir = C.Dir;
					Best.Right = C.Right;
					Best.SignedLateral = Signed;
					Best.Along = Along;
					Best.Urgency = Urgency;
					Best.bVehicle = C.bVehicle;
					Best.SourceActor = C.SourceActor;
				}
			}
			return Best;
		};
		const auto StepValid = [&](const FVector& From, FVector& Candidate) -> bool
		{
			if (!FRTSFormationPlanner::ProjectGround(*World, Candidate, FRTSFormationPlanner::MaxStep, Candidate)
				|| !FRTSFormationPlanner::CanStep(*World, From, Candidate))
			{
				return false;
			}
			if (bStandbyVehicles)
			{
				for (const FP8VehicleHull& Hull : StandbyHulls)
				{
					const double CurDist = P8PointSignedDistanceToRect2D(From, Hull.Center, Hull.YawDeg, P8HullHalfLength, P8HullHalfWidth);
					const double NewDist = P8PointSignedDistanceToRect2D(Candidate, Hull.Center, Hull.YawDeg, P8HullHalfLength, P8HullHalfWidth);
					if (NewDist < P8InfantryHullClearance && NewDist <= CurDist + 1e-6)
					{
						return false;
					}
				}
			}
			for (const TPair<TWeakObjectPtr<AActor>, TPair<FName, FName>>& Pair : Membership)
			{
				const AActor* Other = Pair.Key.Get();
				if (!Other || Other == Actor || IsArmoredVehicleActor(Other))
				{
					continue;
				}
				const FVector OtherPos = Other->GetActorLocation();
				if (FMath::Abs(OtherPos.Z - Candidate.Z) > 140.0)
				{
					continue;
				}
				const double CurrentSq = FVector::DistSquared2D(From, OtherPos);
				const double NewSq = FVector::DistSquared2D(Candidate, OtherPos);
				if (NewSq < FMath::Square(SteeringSeparation) && NewSq <= CurrentSq)
				{
					return false;
				}
			}
			return true;
		};
		const auto TryMoveToward = [&](const FVector& Goal, float Speed, double MaxTravelFromHome) -> bool
		{
			FVector Delta = (Goal - Pos) * FVector(1, 1, 0);
			const double Dist = Delta.Size();
			if (Dist < 1.0)
			{
				return true;
			}
			const FVector Dir = Delta / Dist;
			const double StepLen = FMath::Min(Dist, static_cast<double>(Speed) * DeltaTime);
			FVector Candidate = Pos + Dir * StepLen;
			if (MaxTravelFromHome > 0.0 && FVector::Dist2D(Candidate, Member.StandbyHome) > MaxTravelFromHome)
			{
				return false;
			}
			if (StepValid(Pos, Candidate))
			{
				bool bTurned = false;
				const bool bAdopted = ApplyInfantryMoveWithTurn(Actor, Member, Key, MemberKey, Pos, Candidate, Dir, DeltaTime, bTurned);
				if (bAdopted && bTurned)
				{
					bStandbyTurned = true;
				}
				return bAdopted;
			}
			return false;
		};
		if (Member.StandbyPhase == 0)
		{
			if (Member.StandbyCooldown > 0.0f)
			{
				continue;
			}
			const FThreat Threat = FindThreat(Pos);
			if (!Threat.bHit)
			{
				continue;
			}
			if (Threat.bVehicle && P8MoveLogAllowed(World, Actor, 1.5))
			{
				P8MoveLog(World, FString::Printf(TEXT("[P8Move] standby yield group=%s member=%s pos=(%.0f,%.0f) vehicle=%s along=%.0f lateral=%.0f"),
					*Key.ToString(), *MemberKey.ToString(), Pos.X, Pos.Y, Threat.SourceActor.IsValid() ? *Threat.SourceActor->GetName() : TEXT("?"), Threat.Along, Threat.SignedLateral));
			}
			int32 Side = 0;
			if (FMath::Abs(Threat.SignedLateral) >= 12.0)
			{
				Side = Threat.SignedLateral > 0.0 ? 1 : -1;
			}
			else
			{
				FVector Centroid = FVector::ZeroVector;
				int32 Count = 0;
				for (const TPair<FName, FMember>& Pair : Group.Members)
				{
					if (const AActor* Other = Pair.Value.Actor.Get())
					{
						Centroid += Other->GetActorLocation();
						++Count;
					}
				}
				Centroid /= FMath::Max(1, Count);
				const double GroupLateral = FVector::DotProduct((Pos - Centroid) * FVector(1, 1, 0), Threat.Right);
				Side = GroupLateral > 20.0 ? 1 : (GroupLateral < -20.0 ? -1 : 1);
			}
			FVector Dir = Threat.Right * Side;
			FVector Probe = Pos + Dir * 20.0;
			if (!StepValid(Pos, Probe))
			{
				const FVector Alt = -Dir;
				Probe = Pos + Alt * 20.0;
				if (StepValid(Pos, Probe))
				{
					Dir = Alt;
					Side = -Side;
				}
			}
			Member.StandbySide = Side;
			Member.StandbyDir = Dir;
			Member.StandbyPhase = 1;
			Member.StandbyHold = 0.0f;
			Member.StandbyStuck = 0.0f;
		}
		if (Member.StandbyPhase == 1)
		{
			const FThreat CurrentThreat = FindThreat(Pos);
			const FThreat HomeThreat = FindThreat(Member.StandbyHome);
			if (!CurrentThreat.bHit && !HomeThreat.bHit)
			{
				Member.StandbyHold += DeltaTime;
				if (Member.StandbyHold >= StandbyReleaseDelay)
				{
					Member.StandbyPhase = 2;
				}
			}
			else
			{
				Member.StandbyHold = 0.0f;
				bool bNeedMore = false;
				for (const FCorridor& C : Corridors)
				{
					if (FMath::Abs(Pos.Z - C.Pos.Z) > 140.0)
					{
						continue;
					}
					const FVector Rel = (Pos - C.Pos) * FVector(1, 1, 0);
					const double Along = FVector::DotProduct(Rel, C.Dir);
					if (Along < -C.BackExtend || Along > C.Length)
					{
						continue;
					}
					const double Lateral = FMath::Abs(FVector::DotProduct(Rel, C.Right));
					if (Lateral < C.TriggerLateral && Lateral < C.ClearLateral)
					{
						bNeedMore = true;
						break;
					}
				}
				if (bNeedMore && !Member.StandbyDir.IsNearlyZero())
				{
					const double Traveled = FVector::DotProduct((Pos - Member.StandbyHome) * FVector(1, 1, 0), Member.StandbyDir);
					if (Traveled < StandbyMaxTravel)
					{
						TryMoveToward(Pos + Member.StandbyDir * 100.0, StandbyYieldSpeed * SpeedScale, StandbyMaxTravel);
					}
				}
			}
		}
		else if (Member.StandbyPhase == 2)
		{
			if (FindThreat(Pos).bHit || FindThreat(Member.StandbyHome).bHit)
			{
				Member.StandbyPhase = 1;
				Member.StandbyHold = 0.0f;
				continue;
			}
			if (FVector::Dist2D(Pos, Member.StandbyHome) <= 6.0)
			{
				Member.StandbyPhase = 0;
				Member.StandbySide = 0;
				Member.StandbyDir = FVector::ZeroVector;
				Member.StandbyCooldown = StandbyReturnCooldown;
				continue;
			}
			bool bHomeFree = true;
			FVector HomeFeet = Member.StandbyHome;
			if (!FRTSFormationPlanner::ProjectGround(*World, HomeFeet, FRTSFormationPlanner::MaxStep, HomeFeet)
				|| !FRTSFormationPlanner::IsClear(*World, HomeFeet))
			{
				bHomeFree = false;
			}
			else
			{
				for (const FP8VehicleHull& Hull : StandbyHulls)
				{
					if (P8PointSignedDistanceToRect2D(HomeFeet, Hull.Center, Hull.YawDeg, P8HullHalfLength, P8HullHalfWidth) < P8InfantryHullClearance)
					{
						bHomeFree = false;
						break;
					}
				}
			}
			if (bHomeFree)
			{
				for (const TPair<TWeakObjectPtr<AActor>, TPair<FName, FName>>& Pair : Membership)
				{
					const AActor* Other = Pair.Key.Get();
					if (!Other || Other == Actor)
					{
						continue;
					}
					if (FMath::Abs(Other->GetActorLocation().Z - HomeFeet.Z) <= 140.0
						&& FVector::DistSquared2D(Other->GetActorLocation(), HomeFeet) < FMath::Square(SteeringSeparation + 2.0))
					{
						bHomeFree = false;
						break;
					}
				}
			}
			if (!bHomeFree)
			{
				// Original spot occupied: hold the safe displaced position, never force the return.
				continue;
			}
			TryMoveToward(Member.StandbyHome, StandbyReturnSpeed * SpeedScale, 0.0);
		}
	}
}

void URTSSquadMovementSubsystem::AdvanceGroup(FName Key, FGroup& Group, float DeltaTime, int32& PathBudget)
{
	for (auto It = Group.Members.CreateIterator(); It; ++It)
	{
		AActor* MemberActor = It.Value().Actor.Get();
		const IRTSSelectable* Selectable = Cast<IRTSSelectable>(MemberActor);
		if (!MemberActor || !Selectable || (!Selectable->IsSelectionEligible() && !IsLiveCombatMember(MemberActor)))
		{
			if (MemberActor)
			{
				MemberActor->OnEndPlay.RemoveDynamic(this, &URTSSquadMovementSubsystem::MemberEnded);
			}
			Membership.Remove(It.Value().Actor);
			It.RemoveCurrent();
		}
	}
	if (Group.Members.IsEmpty())
	{
		if (Group.Active.IsSet())
		{
			FinishOrder(Key, Group, EResult::NoMembers);
		}
		for (const FRTSSquadOrder& Order : Group.Pending)
		{
			Publish(Key, Order, EResult::NoMembers);
		}
		Group.Pending.Reset();
		return;
	}
	while (!Group.Active.IsSet() && !Group.Pending.IsEmpty())
	{
		const FRTSSquadOrder Next = Group.Pending[0];
		Group.Pending.RemoveAt(0);
		if (BeginOrder(Key, Group, Next))
		{
			if (Next.Type != ERTSSquadOrderType::EnterBuilding)
			{
				if (URTSCombatSimulation* Combat = GetWorld() ? GetWorld()->GetSubsystem<URTSCombatSimulation>() : nullptr)
				{
					Combat->NotifyGarrisonExternalOrder(Key);
				}
			}
			break;
		}
	}
	if (!Group.Active.IsSet())
	{
		if (const URTSCombatSimulation* Combat = GetWorld() ? GetWorld()->GetSubsystem<URTSCombatSimulation>() : nullptr)
		{
			if (Combat->IsGroupGarrisonActive(Key))
			{
				return;
			}
		}
		AdvanceStandby(Key, Group, DeltaTime);
		return;
	}
	if (Group.Active->Type == ERTSSquadOrderType::HoldPosition)
	{
		Group.bTemporaryPause = false;
		return;
	}
	if (Group.Active->Type == ERTSSquadOrderType::Attack && Group.bTargetInvalid)
	{
		FinishOrder(Key, Group, EResult::TargetLost);
		return;
	}
	if (Group.bTemporaryPause)
	{
		return;
	}
	const bool bOrderNavFallback = RTSNavLab::IsMode3ReplacedFallback(GetWorld(), Key, Group.Active->Sequence);
	const bool bAllowOrderNav = RTSNavLab::NavEnabled(GetWorld()) && !bOrderNavFallback;
	if (Group.Elapsed >= Group.Active->TimeoutSeconds)
	{
		for (const auto& Pair : Group.Members)
		{
			const FMember& M = Pair.Value;
			const AActor* A = M.Actor.Get();
			if (A && M.Slot.IsSet() && !M.bArrived)
			{
				FString NearDbg;
				for (const auto& OtherPair : Membership)
				{
					const AActor* OtherActor = OtherPair.Key.Get();
					if (OtherActor && OtherActor != A && FMath::Abs(OtherActor->GetActorLocation().Z - A->GetActorLocation().Z) <= 140.0)
					{
						const double D = FVector::Dist2D(A->GetActorLocation(), OtherActor->GetActorLocation());
						if (D < 400.0)
						{
							const FGroup* NG = Squads.Find(OtherPair.Value.Key);
							const FMember* NM = NG ? NG->Members.Find(OtherPair.Value.Value) : nullptr;
							NearDbg += FString::Printf(TEXT("%s(seq=%llu,arr=%d,blk=%.1f):%.0f "), *OtherPair.Value.Value.ToString().Right(5),
								static_cast<unsigned long long>(NG && NG->Active.IsSet() ? NG->Active->Sequence : 0), NM && NM->bArrived ? 1 : 0, NM ? NM->BlockedSeconds : 0.0f, D);
						}
					}
				}
				UE_LOG(LogRTSSquadMovement, Warning, TEXT("DIAG timeout Group=%s Member=%s Pos=%s Slot=%s wp0=%s err2d=%.1f dz=%.1f path=%d wp=%d blocked=%.2f near=[%s]"),
					*Key.ToString(), *Pair.Key.ToString(), *A->GetActorLocation().ToCompactString(), *M.Slot->ToCompactString(),
					M.Path.IsValidIndex(M.Waypoint) ? *M.Path[M.Waypoint].ToCompactString() : TEXT("-"),
					FVector::Dist2D(A->GetActorLocation(), *M.Slot), A->GetActorLocation().Z - M.Slot->Z, M.Path.Num(), M.Waypoint, M.BlockedSeconds, *NearDbg);
			}
		}
		FinishOrder(Key, Group, EResult::TimedOut);
		return;
	}
	const float ElapsedBeforeSubstep = Group.Elapsed;
	Group.Elapsed += DeltaTime;
	// P6 exterior outpost automatic west door: orders whose members must cross between the outpost interior and outside
	// (EnterBuilding, leave/withdraw, R retreat, new orders) renew the open request and wait until fully open before planning paths.
	if (URTSCombatSimulation* DoorCombat = GetWorld() ? GetWorld()->GetSubsystem<URTSCombatSimulation>() : nullptr)
	{
		const ERTSSquadOrderType DoorOrderType = Group.Active->Type;
		const bool bDoorOrderRelevant = DoorOrderType == ERTSSquadOrderType::Move || DoorOrderType == ERTSSquadOrderType::EnterBuilding
			|| DoorOrderType == ERTSSquadOrderType::Attack || DoorOrderType == ERTSSquadOrderType::AttackMove
			|| DoorOrderType == ERTSSquadOrderType::Retreat;
		if (bDoorOrderRelevant && DoorCombat->IsCampaignOutpostDoorActive())
		{
			bool bNeedsDoor = false;
			for (const auto& MemberPair : Group.Members)
			{
				const AActor* MemberActor = MemberPair.Value.Actor.Get();
				if (!MemberActor)
				{
					continue;
				}
				const FVector Start = MemberActor->GetActorLocation();
				const FVector Goal = MemberPair.Value.Slot.IsSet() ? *MemberPair.Value.Slot : Group.Active->Destination;
				if (DoorCombat->IsPointInsideCampaignOutpost(Start) != DoorCombat->IsPointInsideCampaignOutpost(Goal))
				{
					bNeedsDoor = true;
					break;
				}
			}
			if (bNeedsDoor)
			{
				DoorCombat->RequestCampaignOutpostDoor(Key);
				if (!DoorCombat->IsCampaignOutpostDoorFullyOpen())
				{
					return;
				}
			}
		}
	}
	const TArray<FName> Keys = SortedKeys(Group.Members);
	if (!Group.Center.IsSet() && !ReserveSlots(Key, Group, Keys))
	{
		FinishOrder(Key, Group, EResult::NoSpace);
		return;
	}
	// Release once the tail (not just the leader) has passed the last row. A
	// cancelled/replaced order no longer owns a reservation. Keep the original timer.
	bool bHoldingExit = false;
	const FExitLane* Lane = nullptr;
	for (FName K : Keys)
	{
		Lane = ExitLanes.Find(Group.Members.FindChecked(K).Actor);
		if (Lane) { break; }
	}
	if (Lane && !Lane->FollowingOrders.IsEmpty())
	{
		double LastRow = 0.0;
		for (const auto& Unit : Group.Members)
		{
			if (Unit.Value.Slot.IsSet()) { LastRow = FMath::Max(LastRow, FVector::DotProduct(*Unit.Value.Slot - *Group.Center, Lane->Axis)); }
		}
		for (const auto& Pair : Squads)
		{
			if (!Pair.Value.Active.IsSet() || !Lane->FollowingOrders.Contains(Pair.Value.Active->Sequence)) { continue; }
			for (const auto& Unit : Pair.Value.Members)
			{
				const AActor* Tail = Unit.Value.Actor.Get();
				if (Tail && !Unit.Value.bArrived && FVector::DotProduct(Tail->GetActorLocation() - *Group.Center, Lane->Axis) < LastRow + BodySeparation + 40.0)
				{
					bHoldingExit = true;
					break;
				}
			}
			if (bHoldingExit) { break; }
		}
		if (!bHoldingExit)
		{
			for (auto& Unit : Group.Members)
			{
				FMember& M = Unit.Value;
				if (const FExitLane* Park = ExitLanes.Find(M.Actor))
				{
					const auto Actor = M.Actor;
					const int32 Rank = M.PriorityRank;
					M = FMember{};
					M.Actor = Actor;
					M.PriorityRank = Rank;
					M.Slot = Park->Home;
					MemberMotionProgress.Remove(Actor);
					ExitLanes.Remove(Actor);
				}
			}
		}
	}
	TArray<FName> MoveKeys = Keys;
	// When every key in the sort set owns a complete merge lane for this group,
	// run the lane in MergeOrder (the same order the entry gate yields to), so each
	// follower observes the leader's fresh position. Otherwise keep PriorityRank order.
	bool bAllMergeOrdered = true;
	TMap<FName, int32> MergeOrderByKey;
	MergeOrderByKey.Reserve(MoveKeys.Num());
	for (FName MemberKey : MoveKeys)
	{
		const FMember& M = Group.Members.FindChecked(MemberKey);
		const FExitLane* MergeLane = M.Actor.IsValid() ? ExitLanes.Find(M.Actor) : nullptr;
		if (!MergeLane || !MergeLane->bMerge || MergeLane->Group != Key || MergeLane->MergeOrder < 0)
		{
			bAllMergeOrdered = false;
			MergeOrderByKey.Reset();
			break;
		}
		MergeOrderByKey.Add(MemberKey, MergeLane->MergeOrder);
	}
	MoveKeys.Sort([&](const FName& A, const FName& B)
	{
		const FMember& MA = Group.Members.FindChecked(A);
		const FMember& MB = Group.Members.FindChecked(B);
		if (bAllMergeOrdered)
		{
			const int32 OA = MergeOrderByKey.FindChecked(A);
			const int32 OB = MergeOrderByKey.FindChecked(B);
			if (OA != OB) { return OA < OB; }
		}
		return MA.PriorityRank == MB.PriorityRank ? FNameLexicalLess()(A, B) : MA.PriorityRank < MB.PriorityRank;
	});
	bool bDone = true;
	int32 UnfinishedMembers = 0;
	int32 CreditedTurnMembers = 0;
	float GroupTurnCreditSeconds = DeltaTime;
	bool bAnyTranslation = false;
	for (FName MemberKey : MoveKeys)
	{
		FMember& Member = Group.Members.FindChecked(MemberKey);
		// Newly registered actors join the next command, not a formation already in flight.
		if (Member.bArrived || !Member.Slot.IsSet())
		{
			if (Member.bArrived && Member.Actor.IsValid() && !IsArmoredVehicleActor(Member.Actor.Get()))
			{
				AdvancePendingFacing(Member, Member.Actor.Get(), Key, MemberKey, DeltaTime);
			}
			continue;
		}
		++UnfinishedMembers;
		const bool bVehicleMember = IsArmoredVehicleActor(Member.Actor.Get());
		FP8HullList MemberHulls;
		P8CollectVehicleHulls(Squads, MemberHulls);
		const FP8RestrictedZone MemberZone = bVehicleMember ? P8MakeOutpostRestrictedZone(GetWorld()) : FP8RestrictedZone{};
		FRTSFormationQuery MemberQuery;
		bool bUseMemberQuery = false;
		if (bVehicleMember)
		{
			MemberQuery = P8MakeVehiclePlannerQuery(Member.Actor.Get(), MemberHulls, MemberZone);
			bUseMemberQuery = true;
		}
		else if (!MemberHulls.IsEmpty())
		{
			MemberQuery = P8MakeInfantryVehicleQuery(MemberHulls);
			bUseMemberQuery = true;
		}
		const auto QCanStep = [&](const FVector& A, const FVector& B) -> bool
		{
			return bUseMemberQuery ? FRTSFormationPlanner::CanStep(*GetWorld(), A, B, MemberQuery) : FRTSFormationPlanner::CanStep(*GetWorld(), A, B);
		};
		const auto QFindPath = [&](const FVector& A, const FVector& B, TArray<FVector>& OutPath, FRTSFormationPathStats* OutStats) -> bool
		{
			return bUseMemberQuery ? FRTSFormationPlanner::FindPath(*GetWorld(), A, B, OutPath, MemberQuery, OutStats) : FRTSFormationPlanner::FindPath(*GetWorld(), A, B, OutPath, FRTSFormationQuery(), OutStats);
		};
		const auto QNavPath = [&](const FVector& A, const FVector& B, TArray<FVector>& OutPath) -> bool
		{
			return RTSNavLab::TryBuildNavPath(*GetWorld(), A, B, OutPath, bUseMemberQuery ? &MemberQuery : nullptr);
		};
		const auto QNavCorridor = [&](const FVector& A, const TArray<FVector>& Corners, TArray<FVector>& OutPath) -> bool
		{
			return RTSNavLab::TryBuildNavCorridorPath(*GetWorld(), A, Corners, OutPath, bUseMemberQuery ? &MemberQuery : nullptr);
		};
		FMemberMotionProgress* PathProgress = Member.Actor.IsValid() ? &MemberMotionProgress.FindOrAdd(Member.Actor) : nullptr;
		if (PathProgress)
		{
			PathProgress->RepathHold = FMath::Max(0.0f, PathProgress->RepathHold - DeltaTime);
		}
		const bool bWaypointBlocked = Member.Path.IsValidIndex(Member.Waypoint) && Member.Actor.IsValid() && PathProgress && PathProgress->RepathHold <= 0.0f
			&& !QCanStep(Member.Actor->GetActorLocation(), Member.Path[Member.Waypoint]);
		if (Member.Path.IsEmpty() || Member.BlockedSeconds >= 2.0f || bWaypointBlocked)
		{
			if (PathBudget > 0 && (Member.Path.IsEmpty() || Member.BlockedSeconds >= 2.0f || !Member.bRetried || bWaypointBlocked))
			{
				--PathBudget;
				if (bOrderNavFallback && RTSNavLab::NavEnabled(GetWorld()))
				{
					RTSNavLab::CountMode3ReplacedNavFallback(GetWorld());
				}
				Member.bRetried |= !Member.Path.IsEmpty();
				if (PathProgress)
				{
					PathProgress->RepathHold = 1.5f;
				}
				Member.Waypoint = 0;
				Member.BestDistance = TNumericLimits<double>::Max();
				Member.BlockedSeconds = Member.SideSeconds = 0;
				// Stay in the through lane until the squad's own turn-off. Never fan out
				// through a preceding squad. Both legs use the same static sweep checks.
				const FVector StartFeet = Member.Actor->GetActorLocation();
				bool bViaLane = false;
				if (const FExitLane* Route = ExitLanes.Find(Member.Actor))
				{
					if (Route->bMerge)
					{
						FVector MergePoint = Route->MergePoint;
						FVector Turn = Route->Turn;
						const FVector RouteAxis = Route->Axis.GetSafeNormal2D();
						const double Along = FVector::DotProduct((StartFeet - MergePoint) * FVector(1, 1, 0), RouteAxis);
						const double ToTurn = FVector::DotProduct((Turn - MergePoint) * FVector(1, 1, 0), RouteAxis);
						// Never send a member back to a MergePoint it has left or a Turn it has passed.
						const bool bPastMerge = Along > ArrivalDistance || FVector::Dist2D(StartFeet, MergePoint) <= ArrivalDistance;
						const bool bPastTurn = Along >= ToTurn - ArrivalDistance || FVector::Dist2D(StartFeet, Turn) <= ArrivalDistance;
						const double SlotAlong = Member.Slot.IsSet()
							? FVector::DotProduct((*Member.Slot - *Group.Center) * FVector(1, 1, 0), RouteAxis)
							: 0.0;
						bool bNearRow = false;
						for (const auto& OtherUnit : Group.Members)
						{
							const FMember& OtherMember = OtherUnit.Value;
							if (&OtherMember == &Member || !OtherMember.Slot.IsSet()) { continue; }
							if (FVector::DotProduct((*OtherMember.Slot - *Group.Center) * FVector(1, 1, 0), RouteAxis) > SlotAlong + MergeRowTolerance)
							{
								bNearRow = true;
								break;
							}
						}
						const FVector RouteAcross(-RouteAxis.Y, RouteAxis.X, 0);
						const double StageBack = BodySeparation - 30.0;
						bool bUseStaged = false;
						FVector StagedDepart = FVector::ZeroVector;
						FVector StagedPoint = FVector::ZeroVector;
						if (bNearRow && !bPastTurn && Member.Slot.IsSet())
						{
							const FVector SlotOffset = (*Member.Slot - *Group.Center) * FVector(1, 1, 0);
							FVector StageLateral = SlotOffset - RouteAxis * SlotAlong;
							if (StageLateral.Size() <= ArrivalDistance + 2.0)
							{
								StageLateral += RouteAcross * (FRTSFormationPlanner::Spacing * 2.0);
							}
							FVector Stage = *Group.Center + RouteAxis * (SlotAlong - StageBack) + StageLateral;
							FVector Depart = *Group.Center + RouteAxis * (SlotAlong - StageBack - 80.0);
							if (FVector::DotProduct((Depart - StartFeet) * FVector(1, 1, 0), RouteAxis) > ArrivalDistance
								&& FRTSFormationPlanner::ProjectGround(*GetWorld(), Depart, 48.0, Depart)
								&& FRTSFormationPlanner::ProjectGround(*GetWorld(), Stage, 48.0, Stage)
								&& QCanStep(Depart, Stage)
								&& QCanStep(Stage, *Member.Slot))
							{
								bUseStaged = true;
								StagedDepart = Depart;
								StagedPoint = Stage;
							}
						}
						TArray<FVector, TInlineAllocator<5>> ViaPoints;
						if (!bPastMerge)
						{
							// Converge diagonally toward the shared axis while advancing, instead of sliding
							// sideways at a fixed merge row and only then joining the lane.
							const FVector Across(-RouteAxis.Y, RouteAxis.X, 0);
							const double LateralToAxis = FMath::Abs(FVector::DotProduct((StartFeet - MergePoint) * FVector(1, 1, 0), Across));
							FVector Converge = MergePoint;
							bool bUseConverge = false;
							if (LateralToAxis > ArrivalDistance && LateralToAxis <= BodySeparation * 3.0)
							{
								Converge = MergePoint + RouteAxis * FMath::Max(LateralToAxis, ArrivalDistance + 8.0);
								bUseConverge = FRTSFormationPlanner::ProjectGround(*GetWorld(), Converge, 48.0, Converge)
									&& FVector::DotProduct((Turn - Converge) * FVector(1, 1, 0), RouteAxis) > ArrivalDistance
									&& FVector::Dist2D(StartFeet, Converge) > ArrivalDistance
									&& QCanStep(StartFeet, Converge)
									&& QCanStep(Converge, Turn);
							}
							ViaPoints.Add(bUseConverge ? Converge : MergePoint);
						}
						if (bUseStaged)
						{
							if (FVector::Dist2D(StartFeet, StagedDepart) > ArrivalDistance) { ViaPoints.Add(StagedDepart); }
							if (FVector::Dist2D(StartFeet, StagedPoint) > ArrivalDistance) { ViaPoints.Add(StagedPoint); }
						}
						else if (!bPastTurn) { ViaPoints.Add(Turn); }
						bool bValidVia = FRTSFormationPlanner::ProjectGround(*GetWorld(), MergePoint, 48.0, MergePoint)
							&& FRTSFormationPlanner::ProjectGround(*GetWorld(), Turn, 48.0, Turn);
						FVector Prev = StartFeet;
						for (int32 I = 0; I < ViaPoints.Num() && bValidVia; ++I)
						{
							if (!FRTSFormationPlanner::ProjectGround(*GetWorld(), ViaPoints[I], 48.0, ViaPoints[I])
								|| !QCanStep(Prev, ViaPoints[I]))
							{
								bValidVia = false;
								break;
							}
							Prev = ViaPoints[I];
						}
						if (bValidVia && !QCanStep(Prev, *Member.Slot))
						{
							bValidVia = false;
						}
						if (bValidVia)
						{
							Member.Path.Reset();
							for (const FVector& Point : ViaPoints)
							{
								if (FVector::Dist2D(StartFeet, Point) > ArrivalDistance) { Member.Path.Add(Point); }
							}
							Member.Path.Add(*Member.Slot);
							bViaLane = true;
							if (bAllowOrderNav)
							{
								TArray<FVector> NavPath;
								if (QNavCorridor(StartFeet, Member.Path, NavPath))
								{
									Member.Path = MoveTemp(NavPath);
								}
							}
						}
					}
					if (!bViaLane)
					{
						FVector Turn = *Group.Center - Route->Axis * FRTSFormationPlanner::Spacing;
						if (FVector::DotProduct(Turn - StartFeet, Route->Axis) > ArrivalDistance
							&& FRTSFormationPlanner::ProjectGround(*GetWorld(), Turn, 48.0, Turn)
							&& QCanStep(Turn, *Member.Slot))
						{
							bool bRouted = false;
							if (bAllowOrderNav)
							{
								TArray<FVector> Corners;
								Corners.Add(Turn);
								Corners.Add(*Member.Slot);
								TArray<FVector> NavPath;
								if (QNavCorridor(StartFeet, Corners, NavPath))
								{
									Member.Path = MoveTemp(NavPath);
									bRouted = true;
								}
							}
							if (!bRouted && QFindPath(StartFeet, Turn, Member.Path, nullptr))
							{
								Member.Path.Add(*Member.Slot);
								bRouted = true;
							}
							if (bRouted) { bViaLane = true; }
						}
					}
				}
				if (!bViaLane)
				{
					bool bRouted = false;
					bool bRouteNav = false;
					FRTSFormationPathStats PlanStats;
					if (bAllowOrderNav)
					{
						TArray<FVector> NavPath;
						if (QNavPath(StartFeet, *Member.Slot, NavPath))
						{
							Member.Path = MoveTemp(NavPath);
							bRouted = true;
							bRouteNav = true;
						}
					}
					if (!bRouted && !QFindPath(StartFeet, *Member.Slot, Member.Path, &PlanStats))
					{
						if (bVehicleMember)
						{
							P8MoveLog(GetWorld(), FString::Printf(TEXT("[P8Move] vehicle nopath key=%s from=(%.0f,%.0f) to=(%.0f,%.0f) hullYaw=%.1f"),
								*MemberKey.ToString(), StartFeet.X, StartFeet.Y, Member.Slot->X, Member.Slot->Y, Member.Actor.IsValid() ? Member.Actor->GetActorRotation().Yaw : 0.0f));
						}
						FinishOrder(Key, Group, EResult::NoPath, MemberKey);
						return;
					}
					if (bRouted)
					{
						const uint64 PlanSequence = Group.Active.IsSet() ? Group.Active->Sequence : 0;
						if (GP8MoveLog.World.Get() != GetWorld())
						{
							GP8MoveLog = FP8MoveLogState{};
							GP8MoveLog.World = GetWorld();
						}
						uint64& LastPlanSeq = GP8MoveLog.LastPlanSequence.FindOrAdd(Member.Actor);
						if (bVehicleMember || (bUseMemberQuery && LastPlanSeq != PlanSequence))
						{
							LastPlanSeq = PlanSequence;
							const FVector PlanPos = Member.Actor.IsValid() ? Member.Actor->GetActorLocation() : FVector::ZeroVector;
							P8MoveLog(GetWorld(), FString::Printf(TEXT("[P8Move] plan key=%s role=%s mode=%d way=%s pts=%d expanded=%d hullQuery=%d from=(%.0f,%.0f) slot=(%.0f,%.0f) yaw=%.1f"),
								*MemberKey.ToString(), bVehicleMember ? TEXT("vehicle") : TEXT("infantry"), RTSNavLab::GetMode(GetWorld()),
								bRouteNav ? TEXT("recast") : (PlanStats.bDirectLine ? TEXT("direct") : TEXT("astar")), Member.Path.Num(), PlanStats.ExpandedNodes,
								bUseMemberQuery ? 1 : 0, PlanPos.X, PlanPos.Y, Member.Slot->X, Member.Slot->Y, Member.Actor.IsValid() ? Member.Actor->GetActorRotation().Yaw : 0.0f));
						}
					}
				}
			}
		}
		if (!Member.Path.IsEmpty())
		{
			AActor* MovingActor = Member.Actor.Get();
			bool bHoldForMerge = false;
			bool bMemberValidTurn = false;
			bool bMemberTranslated = false;
			bool bVehTurnProgress = false;
			float VehTurnCreditSeconds = 0.0f;
			if (MovingActor)
			{
				if (const FExitLane* MyLane = ExitLanes.Find(Member.Actor))
				{
					if (MyLane->bMerge)
					{
						const FVector Pos = MovingActor->GetActorLocation();
						const FVector Axis = MyLane->Axis.GetSafeNormal2D();
						const FVector Across(-Axis.Y, Axis.X, 0);
						const double Lateral = FMath::Abs(FVector::DotProduct(Pos - MyLane->MergePoint, Across));
						const double Along = FVector::DotProduct(Pos - MyLane->MergePoint, Axis);
						const double ToTurn = FVector::DotProduct(MyLane->Turn - MyLane->MergePoint, Axis);
						// Gate stays active during a diagonal approach; it opens once we are on the axis or past the turn.
						const bool bStarted = Lateral <= ArrivalDistance + 2.0 || Along > ToTurn + ArrivalDistance;
						if (!bStarted)
						{
							for (const auto& OtherLanePair : ExitLanes)
							{
								const AActor* OtherActor = OtherLanePair.Key.Get();
								if (!OtherActor || OtherActor == MovingActor) { continue; }
								const FExitLane& OtherLane = OtherLanePair.Value;
								if (!OtherLane.bMerge || FVector::DotProduct(OtherLane.Axis, Axis) < 0.9) { continue; }
								const TPair<FName, FName>* OtherKeys = Membership.Find(OtherLanePair.Key);
								const FGroup* OtherGroup = OtherKeys ? Squads.Find(OtherKeys->Key) : nullptr;
								const FMember* OtherMember = OtherGroup ? OtherGroup->Members.Find(OtherKeys->Value) : nullptr;
								if (!OtherGroup || !OtherGroup->Active.IsSet() || !OtherMember || OtherMember->bArrived) { continue; }
								const double OtherAhead = FVector::DotProduct(OtherLane.MergePoint - MyLane->MergePoint, Axis);
								bool bPredecessor = OtherAhead > MergeRowTolerance;
								if (!bPredecessor && FMath::Abs(OtherAhead) <= MergeRowTolerance)
								{
									bPredecessor = OtherLane.Group == MyLane->Group
										? OtherLane.MergeOrder < MyLane->MergeOrder
										: FNameLexicalLess()(OtherLane.Group, MyLane->Group);
								}
								if (!bPredecessor) { continue; }
								const FVector OtherPos = OtherActor->GetActorLocation();
								const FVector OtherAxis = OtherLane.Axis.GetSafeNormal2D();
								// A predecessor already past its own turn has cleared the shared lane.
								if (FVector::DotProduct(OtherLane.Turn - OtherPos, OtherAxis) <= ArrivalDistance) { continue; }
								const double LaneAlign = FMath::Clamp(FVector::DotProduct(OtherAxis, Axis), 0.0, 1.0);
								const double GateDistance = 270.0 + (1.0 - LaneAlign) * 50.0;
								if (FVector::DotProduct(OtherPos - MyLane->MergePoint, Axis) < GateDistance)
								{
									bHoldForMerge = true;
									break;
								}
							}
						}
						// Near-row members stage off-axis beside their slot and only settle in after far-row
						// members of the same squad have cleared the near row.
						if (!bHoldForMerge && Group.Center.IsSet() && Member.Slot.IsSet())
						{
							const FVector SlotAxis = MyLane->Axis.GetSafeNormal2D();
							if (!SlotAxis.IsNearlyZero())
							{
								const FVector SlotAcross(-SlotAxis.Y, SlotAxis.X, 0);
								const FVector SlotOffset = (*Member.Slot - *Group.Center) * FVector(1, 1, 0);
								const double MySlotAlong = FVector::DotProduct(SlotOffset, SlotAxis);
								bool bHasFarRow = false;
								bool bFarCleared = true;
								for (const auto& OtherUnit : Group.Members)
								{
									const FMember& OtherMember = OtherUnit.Value;
									const AActor* OtherActor = OtherMember.Actor.Get();
									if (&OtherMember == &Member || !OtherActor || OtherMember.bArrived || !OtherMember.Slot.IsSet()) { continue; }
									const double OtherSlotAlong = FVector::DotProduct((*OtherMember.Slot - *Group.Center) * FVector(1, 1, 0), SlotAxis);
									if (OtherSlotAlong <= MySlotAlong + MergeRowTolerance) { continue; }
									bHasFarRow = true;
									const double OtherAlong = FVector::DotProduct((OtherActor->GetActorLocation() - *Group.Center) * FVector(1, 1, 0), SlotAxis);
									if (OtherAlong < MySlotAlong + BodySeparation + 20.0) { bFarCleared = false; break; }
								}
								if (bHasFarRow && !bFarCleared)
								{
									FVector StageLateral = SlotOffset - SlotAxis * MySlotAlong;
									if (StageLateral.Size() <= ArrivalDistance + 2.0)
									{
										StageLateral += SlotAcross * (FRTSFormationPlanner::Spacing * 2.0);
									}
									FVector Stage = *Group.Center + SlotAxis * (MySlotAlong - (BodySeparation - 30.0)) + StageLateral;
									if (FRTSFormationPlanner::ProjectGround(*GetWorld(), Stage, 48.0, Stage)
										&& FVector::DistSquared2D(MovingActor->GetActorLocation(), Stage) <= FMath::Square(ArrivalDistance + 8.0))
									{
										bHoldForMerge = true;
									}
								}
							}
						}
					}
				}
			}
			if (bHoldForMerge)
			{
				Member.bCoordinatedWait = true;
				if (RTSNavLab::OrcaEnabled(GetWorld())) { RTSNavLab::CountOrcaBypassHold(GetWorld()); }
			}
			else if (bVehicleMember && MovingActor)
			{
				// P8 vehicle: moves along the vehicle-sized path, turns its hull along the route, ignores
				// soldiers (never brakes or steers for them), never uses ORCA, cannot clip WorldStatic,
				// other vehicles or the B outpost/door restriction zone.
				UWorld& VehicleWorld = *GetWorld();
				const FVector VehFrom = MovingActor->GetActorLocation();
				if (!Member.bVehTurnCreditAnchorSet)
				{
					Member.bVehTurnCreditAnchorSet = true;
					Member.VehTurnCreditAnchor = VehFrom;
				}
				const float VehSpeed = Group.Active->Speed * Group.SpeedScale * GetGlobalSquadSpeedScale(this);
				const uint64 VehSeq = Group.Active.IsSet() ? Group.Active->Sequence : 0;
				const bool bWasArrived = Member.bArrived;
				if (!bWasArrived && FVector::DistSquared2D(VehFrom, *Member.Slot) <= FMath::Square(ArrivalDistance)
					&& FMath::Abs(VehFrom.Z - Member.Slot->Z) <= FRTSFormationPlanner::MaxStep)
				{
					Member.Waypoint = Member.Path.Num();
					Member.bArrived = true;
					Member.BlockedSeconds = Member.SideSeconds = 0;
					TurnTelemetryEnd(Member, MovingActor, TEXT("arrived"));
				}
				else if (Member.Path.IsValidIndex(Member.Waypoint))
				{
					if (Member.bHasCorridorPrev && DeltaTime > 0.0f)
					{
						const FVector Velocity = (VehFrom - Member.CorridorPrev) / FMath::Max(DeltaTime, 0.001f);
						Member.CorridorVel = FMath::Lerp(Member.CorridorVel, Velocity, FMath::Clamp(DeltaTime * 9.0f, 0.0f, 1.0f));
					}
					Member.CorridorPrev = VehFrom;
					Member.bHasCorridorPrev = true;
					while (Member.Path.IsValidIndex(Member.Waypoint))
					{
						const FVector Target = Member.Path[Member.Waypoint];
						if (FVector::DistSquared2D(VehFrom, Target) <= FMath::Square(P8VehicleArrivalRadius) && FMath::Abs(VehFrom.Z - Target.Z) <= FRTSFormationPlanner::MaxStep)
						{
							++Member.Waypoint;
							continue;
						}
						break;
					}
					if (!Member.Path.IsValidIndex(Member.Waypoint))
					{
						Member.bArrived = Member.Slot.IsSet() && FVector::DistSquared2D(VehFrom, *Member.Slot) <= FMath::Square(P8VehicleArrivalRadius * 2.0);
						Member.BlockedSeconds = 0;
						TurnTelemetryEnd(Member, MovingActor, TEXT("arrived"));
					}
					else
					{
						const FVector Target = Member.Path[Member.Waypoint];
						const FVector Delta2D = (Target - VehFrom) * FVector(1, 1, 0);
						const double VehDist = Delta2D.Size();
						const FVector VehForward = VehDist > 1e-6 ? Delta2D / VehDist : MovingActor->GetActorForwardVector().GetSafeNormal2D();
						Member.Heading = VehForward;
						const double SubstepTime = FMath::Min(static_cast<double>(DeltaTime), static_cast<double>(MaxSimulationStep));
						const float OldYaw = MovingActor->GetActorRotation().Yaw;
						const float DesiredYaw = FMath::RadiansToDegrees(FMath::Atan2(VehForward.Y, VehForward.X));
						const float TurnRate = GetVehicleTurnRateDeg();
						float YawDelta = FMath::FindDeltaAngleDegrees(OldYaw, DesiredYaw);
						if (FMath::Abs(FMath::Abs(YawDelta) - 180.0f) < 1e-3f)
						{
							YawDelta = 180.0f;
						}
						const float AbsYawDelta = FMath::Abs(YawDelta);
						constexpr float VehicleFaceToleranceDeg = 0.1f;
						bool bAligned = AbsYawDelta <= VehicleFaceToleranceDeg;
						float NewYaw = OldYaw;
						double RemainingTime = SubstepTime;
						bool bVehBlocked = false;
						bool bVehRotated = false;
						if (!bAligned)
						{
							RemainingTime = 0.0;
							if (AbsYawDelta <= TurnRate * static_cast<float>(SubstepTime))
							{
								NewYaw = FMath::UnwindDegrees(OldYaw + YawDelta);
								RemainingTime = FMath::Max(0.0, SubstepTime - static_cast<double>(AbsYawDelta) / FMath::Max(static_cast<double>(TurnRate), 1e-3));
								bAligned = true;
							}
							else
							{
								NewYaw = FMath::UnwindDegrees(OldYaw + FMath::Sign(YawDelta) * TurnRate * static_cast<float>(SubstepTime));
							}
							const bool bRotateClear = !P8PointInRestrictedZone(VehFrom, MemberZone)
								&& FRTSFormationPlanner::IsClear(VehicleWorld, VehFrom, MemberQuery)
								&& !P8VehicleOverlapsOther(MovingActor, VehFrom, NewYaw, MemberHulls);
							if (bRotateClear && MovingActor->SetActorLocationAndRotation(VehFrom, FRotator(0.0f, NewYaw, 0.0f), true))
							{
								const float AppliedDelta = FMath::FindDeltaAngleDegrees(OldYaw, NewYaw);
								bVehRotated = true;
								bMemberValidTurn = true;
								if (FMath::Abs(AppliedDelta) > 1e-4f)
								{
									if (!Member.bTurnActive)
									{
										TurnTelemetryBegin(Member, MovingActor, Key, MemberKey, OldYaw, DesiredYaw, VehFrom, TurnRate);
									}
									TurnTelemetryRecord(Member, DesiredYaw, NewYaw, VehFrom, static_cast<float>(SubstepTime), TurnRate, AppliedDelta);
									const float RemainingAngle = FMath::Abs(FMath::FindDeltaAngleDegrees(NewYaw, DesiredYaw));
									const float ProgressDeg = FMath::Max(0.0f, AbsYawDelta - RemainingAngle);
									const float BudgetBefore = FMath::Max(0.0f, VehicleTurnCreditDeg - Member.VehTurnCreditUsedDeg);
									if (ProgressDeg > 1e-3f && BudgetBefore > 1e-3f && TurnRate > 1e-3f)
									{
										const float CreditedDeg = FMath::Min(ProgressDeg, BudgetBefore);
										Member.VehTurnCreditUsedDeg += CreditedDeg;
										VehTurnCreditSeconds = FMath::Clamp(CreditedDeg / TurnRate, 0.0f, static_cast<float>(SubstepTime));
										bVehTurnProgress = true;
										if (IsRTSTurnDebugEnabled() && Member.VehTurnCreditUsedDeg >= VehicleTurnCreditDeg - 1e-3f && RTSTurnLogAllowed(MovingActor, 0.5))
										{
											UE_LOG(LogRTSSquadMovement, Warning, TEXT("[RTSTurn] credit-exhausted group=%s member=%s actor=%s usedDeg=%.1f angle=%.1f budget=%.2fs"),
												*Key.ToString(), *MemberKey.ToString(), *MovingActor->GetName(), Member.VehTurnCreditUsedDeg, AbsYawDelta, VehicleTurnCreditDeg / TurnRate);
										}
									}
								}
								if (bAligned)
								{
									TurnTelemetryEnd(Member, MovingActor, TEXT("aligned"));
								}
							}
							else
							{
								bVehBlocked = true;
								NewYaw = OldYaw;
								RemainingTime = 0.0;
								TurnTelemetryEnd(Member, MovingActor, TEXT("blocked"));
							}
						}
						if (!bVehBlocked && bAligned && RemainingTime > 1e-9 && VehDist > 1e-6)
						{
							const double MoveStep = FMath::Min(VehDist, static_cast<double>(VehSpeed) * RemainingTime);
							if (MoveStep > 1e-6)
							{
								FVector Next = VehFrom + VehForward * MoveStep;
								bool bMoveBlocked = false;
								if (!FRTSFormationPlanner::ProjectGround(VehicleWorld, Next, FRTSFormationPlanner::MaxStep, Next)
									|| P8PointInRestrictedZone(Next, MemberZone)
									|| !FRTSFormationPlanner::CanStep(VehicleWorld, VehFrom, Next, MemberQuery)
									|| P8VehicleOverlapsOther(MovingActor, Next, NewYaw, MemberHulls))
								{
									bMoveBlocked = true;
								}
								if (!bMoveBlocked)
								{
									if (!MovingActor->SetActorLocationAndRotation(Next, FRotator(0.0f, NewYaw, 0.0f), true))
									{
										bMoveBlocked = true;
									}
									else
									{
										bMemberTranslated = true;
										if (FVector::Dist2D(Next, Member.VehTurnCreditAnchor) >= VehicleTurnCreditResetDistance)
										{
											Member.VehTurnCreditAnchor = Next;
											Member.VehTurnCreditUsedDeg = 0.0f;
										}
										if (FVector::DistSquared2D(Next, *Member.Slot) <= FMath::Square(ArrivalDistance) && FMath::Abs(Next.Z - Member.Slot->Z) <= FRTSFormationPlanner::MaxStep)
										{
											Member.Waypoint = Member.Path.Num();
											Member.bArrived = true;
											Member.BlockedSeconds = 0;
											TurnTelemetryEnd(Member, MovingActor, TEXT("arrived"));
										}
									}
								}
								if (bMoveBlocked)
								{
									bVehBlocked = true;
								}
							}
						}
						if (bMemberTranslated || (bVehRotated && bVehTurnProgress))
						{
							// Only translation or credited alignment-progress turning is progress; spinning cannot reset stall timers.
							Member.BlockedSeconds = 0.0f;
						}
						else
						{
							Member.BlockedSeconds += DeltaTime;
						}
						if (VehDist < Member.BestDistance - 6.0)
						{
							Member.BestDistance = VehDist;
						}
						if (bVehBlocked && P8MoveLogAllowed(&VehicleWorld, MovingActor, 0.75))
						{
							P8MoveLog(&VehicleWorld, FString::Printf(TEXT("[P8Move] vehicle blocked key=%s pos=(%.0f,%.0f) yaw=%.1f target=(%.0f,%.0f) blocked=%.2f"),
								*MemberKey.ToString(), VehFrom.X, VehFrom.Y, OldYaw, Target.X, Target.Y, Member.BlockedSeconds));
						}
					}
				}
				else
				{
					Member.bArrived = Member.Slot.IsSet() && FVector::DistSquared2D(VehFrom, *Member.Slot) <= FMath::Square(P8VehicleArrivalRadius * 2.0);
					if (Member.bArrived)
					{
						TurnTelemetryEnd(Member, MovingActor, TEXT("arrived"));
					}
				}
				if (!bWasArrived && Member.bArrived)
				{
					const FVector ArrivedLoc = MovingActor->GetActorLocation();
					P8MoveLog(&VehicleWorld, FString::Printf(TEXT("[P8Move] vehicle arrived key=%s seq=%llu pos=(%.0f,%.0f) yaw=%.1f"),
						*MemberKey.ToString(), static_cast<unsigned long long>(VehSeq), ArrivedLoc.X, ArrivedLoc.Y, MovingActor->GetActorRotation().Yaw));
				}
			}
			else
			{
				const FVector InfFrom = MovingActor->GetActorLocation();
				const float InfFromYaw = MovingActor->GetActorRotation().Yaw;
				AdvanceMember(Member, Group, Group.Active->Speed * Group.SpeedScale * GetGlobalSquadSpeedScale(this), DeltaTime);
				if (FVector::DistSquared(MovingActor->GetActorLocation(), InfFrom) <= 1e-6
					&& FMath::Abs(FMath::FindDeltaAngleDegrees(InfFromYaw, MovingActor->GetActorRotation().Yaw)) <= 1e-4f)
				{
					AdvancePendingFacing(Member, MovingActor, Key, MemberKey, DeltaTime);
				}
			}
			if (bVehTurnProgress && !bMemberTranslated)
			{
				++CreditedTurnMembers;
				GroupTurnCreditSeconds = FMath::Min(GroupTurnCreditSeconds, VehTurnCreditSeconds);
			}
			if (bMemberTranslated)
			{
				bAnyTranslation = true;
			}
			if (MovingActor)
			{
				FMemberMotionProgress& Progress = MemberMotionProgress.FindOrAdd(MovingActor);
				const FVector Location = MovingActor->GetActorLocation();
				if (Member.bCoordinatedWait || (bMemberValidTurn && bVehTurnProgress))
				{
					Progress.bInit = true;
					Progress.Anchor = Location;
					Progress.StillSeconds = 0.0f;
				}
				else if (!Progress.bInit)
				{
					Progress.bInit = true;
					Progress.Anchor = Location;
					Progress.StillSeconds = 0.0f;
				}
				else if (FVector::DistSquared2D(Location, Progress.Anchor) >= FMath::Square(4.0))
				{
					Progress.Anchor = Location;
					Progress.StillSeconds = 0.0f;
				}
				else
				{
					Progress.StillSeconds += DeltaTime;
					bool bNeighbourFlowing = false;
					for (const auto& Pair : Membership)
					{
						const AActor* Other = Pair.Key.Get();
						if (!Other || Other == MovingActor)
						{
							continue;
						}
						if (FVector::DistSquared2D(Location, Other->GetActorLocation()) <= FMath::Square(BodySeparation + 240.0))
						{
							if (const FMemberMotionProgress* OtherProgress = MemberMotionProgress.Find(Other))
							{
								if (OtherProgress->StillSeconds < 0.35f)
								{
									bNeighbourFlowing = true;
									break;
								}
							}
						}
					}
					if (bNeighbourFlowing)
					{
						Progress.StillSeconds = 0.0f;
					}
				}
				if (!Member.bArrived && Progress.StillSeconds >= StallSeconds)
				{
					FString Near;
					for (const auto& Pair : Membership)
					{
						const AActor* Other = Pair.Key.Get();
						if (Other && Other != MovingActor && FMath::Abs(Other->GetActorLocation().Z - Location.Z) <= 140.0)
						{
							const double D = FVector::Dist2D(Location, Other->GetActorLocation());
							if (D < 500.0)
							{
								Near += FString::Printf(TEXT("%s:%.0f@%.0f,%.0f "), *Pair.Value.Value.ToString().Right(2), D, Other->GetActorLocation().X, Other->GetActorLocation().Y);
							}
						}
					}
					UE_LOG(LogRTSSquadMovement, Warning, TEXT("DIAG stall Group=%s Member=%s Pos=%s Slot=%s WP=%d/%d WP0=%s Still=%.2f Blocked=%.2f Near=[%s]"),
						*Key.ToString(), *MemberKey.ToString(), *Location.ToCompactString(), Member.Slot ? *Member.Slot->ToCompactString() : TEXT("-"),
						Member.Waypoint, Member.Path.Num(), Member.Path.IsValidIndex(Member.Waypoint) ? *Member.Path[Member.Waypoint].ToCompactString() : TEXT("-"),
						Progress.StillSeconds, Member.BlockedSeconds, *Near);
					FinishOrder(Key, Group, EResult::Stalled, MemberKey);
					return;
				}
			}
		}
		bDone &= Member.bArrived;
	}
	if (UnfinishedMembers > 0 && CreditedTurnMembers == UnfinishedMembers && !bAnyTranslation)
	{
		// Only finite alignment-progress turn credit is deducted from order timeout; replanning never resets it.
		Group.Elapsed = FMath::Max(ElapsedBeforeSubstep, Group.Elapsed - FMath::Clamp(GroupTurnCreditSeconds, 0.0f, DeltaTime));
	}
	if (bDone && !bHoldingExit)
	{
		for (const auto& Unit : Group.Members) { ExitLanes.Remove(Unit.Value.Actor); }
		FinishOrder(Key, Group, EResult::Arrived);
	}
}

void URTSSquadMovementSubsystem::Tick(float DeltaTime)
{
	Super::Tick(DeltaTime);
	UWorld* World = GetWorld();
	if (bEnding || !World || !World->HasBegunPlay() || World->IsPaused() || DeltaTime <= 0 || TerminalLockedSubsystems.Contains(this))
	{
		return;
	}
	if (const URTSCombatSimulation* BriefingCombat = World->GetSubsystem<URTSCombatSimulation>())
	{
		if (BriefingCombat->IsCampaignBriefingFrozen())
		{
			return;
		}
	}
	if (!bDiscovered)
	{
		RefreshMembers();
	}
	{
		// One sparse summary per world when armored vehicles are present (never per frame).
		FP8HullList LogHulls;
		P8CollectVehicleHulls(Squads, LogHulls);
		if (!LogHulls.IsEmpty() && (!GP8MoveLog.bSummaryLogged || GP8MoveLog.World.Get() != World))
		{
			GP8MoveLog = FP8MoveLogState{};
			GP8MoveLog.World = World;
			GP8MoveLog.bSummaryLogged = true;
			FString Text = FString::Printf(TEXT("[P8Move] vehicles n=%d hull=%.0fx%.0f boundR=%.0f infantryClear=%.0f"),
				LogHulls.Num(), P8HullHalfLength * 2.0, P8HullHalfWidth * 2.0, P8VehicleBoundingRadius, P8InfantryHullClearance);
			for (const FP8VehicleHull& Hull : LogHulls)
			{
				const AActor* HullActor = Hull.Actor.Get();
				Text += FString::Printf(TEXT(" [%s pos=(%.0f,%.0f) yaw=%.1f]"), HullActor ? *HullActor->GetName() : TEXT("?"), Hull.Center.X, Hull.Center.Y, Hull.YawDeg);
			}
			P8MoveLog(World, Text);
		}
	}
	// Keep simulation movement and timeout accounting on the same bounded clock.
	const int32 SubstepCount = FMath::Max(1, FMath::CeilToInt(DeltaTime / MaxSimulationStep));
	const float SubstepDelta = DeltaTime / SubstepCount;
	// Scale path work with elapsed game time instead of a fixed per-frame cap.
	int32 PathBudget = FMath::Clamp(FMath::CeilToInt(120.0f * DeltaTime), 2, 64);
	TArray<FName> SquadKeys = SortedKeys(Squads);
	const auto SequenceOf = [this](const FName& Key)
	{
		const FGroup* Group = Squads.Find(Key);
		return Group && Group->Active.IsSet() ? Group->Active->Sequence : MAX_uint64;
	};
	SquadKeys.Sort([&](const FName& A, const FName& B)
	{
		const uint64 SA = SequenceOf(A), SB = SequenceOf(B);
		return SA == SB ? FNameLexicalLess()(A, B) : SA < SB;
	});
	if (URTSCombatSimulation* Combat = World->GetSubsystem<URTSCombatSimulation>())
	{
		for (FName Key : SquadKeys)
		{
			FGroup* Group = Squads.Find(Key);
			if (!Group)
			{
				continue;
			}
			Group->bTemporaryPause = false;
			Group->bTargetInvalid = false;
			if (!Group->Active.IsSet())
			{
				continue;
			}
			const ERTSSquadOrderType Type = Group->Active->Type;
			if (Type == ERTSSquadOrderType::HoldPosition)
			{
				continue;
			}
			if (Type == ERTSSquadOrderType::Attack)
			{
				FVector TargetDestination = FVector::ZeroVector;
				if (!ResolveAttackDestination(Key, Group->Active->TargetUnitKey, TargetDestination))
				{
					Group->bTargetInvalid = true;
					continue;
				}
				if (FVector::DistSquared2D(TargetDestination, Group->Active->Destination) > FMath::Square(300.0))
				{
					Group->Active->Destination = TargetDestination;
					ClearMotion(*Group);
				}
				else
				{
					Group->Active->Destination = TargetDestination;
				}
				// Engagement does not halt Attack tracking: keep advancing while maintaining target validity.
			}
			else if (Type == ERTSSquadOrderType::AttackMove)
			{
				// Engagement does not halt AttackMove: suppression speed scaling, arrival and queue timing stay active.
			}
		}
	}
	for (int32 Step = 0; Step < SubstepCount; ++Step)
	{
		RTSNavLab::BeginSubstep(World, SubstepDelta, Membership);
		for (FName Key : SquadKeys)
		{
			if (FGroup* Group = Squads.Find(Key))
			{
				AdvanceGroup(Key, *Group, SubstepDelta, PathBudget);
			}
		}
	}
	// Publish only after every group has advanced, never from a partial substep.
	if (URTSCombatSimulation* Sight = World->GetSubsystem<URTSCombatSimulation>())
	{
		Sight->SyncFogContacts();
	}
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
	TickSquadDevProbe(*this, DeltaTime);
	TickP2Probe(*this, DeltaTime);
	TickP3Probe(*this, DeltaTime);
#endif
}

void URTSSquadMovementSubsystem::OnWorldEndPlay(UWorld& InWorld)
{
	ResetState();
	Super::OnWorldEndPlay(InWorld);
}

void URTSSquadMovementSubsystem::Deinitialize()
{
	ResetState();
	Super::Deinitialize();
}

void URTSSquadMovementSubsystem::ResetState()
{
	bEnding = true;
	for (const auto& Pair : Membership)
	{
		if (AActor* Actor = Pair.Key.Get())
		{
			Actor->OnEndPlay.RemoveDynamic(this, &URTSSquadMovementSubsystem::MemberEnded);
		}
	}
	Membership.Reset();
	Squads.Reset();
	Feedback.Reset();
	ExitLanes.Reset();
	MemberMotionProgress.Reset();
	ResetRTSTurnDebugLog();
	GP8MoveLog = FP8MoveLogState{};
	GlobalSquadSpeedScales.Remove(this);
	TerminalLockedSubsystems.Remove(this);
	RTSNavLab::Reset(GetWorld());
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
	ResetSquadDevProbe();
	ResetP2Probe();
	ResetP3Probe();
#endif
}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
namespace
{
	const FName GDevGroups[] = {TEXT("P01_02_Group_01"), TEXT("P01_02_Group_02"), TEXT("P01_02_Group_03")};
	constexpr double GDevBodySeparation = FRTSFormationPlanner::Radius * 2.0;

	enum class EDevScenario : uint8 { None, Gap, Silo, Cross, Reorder, Queue, Formation, Invalid, Column, Yield, Retreat };

	struct FDevTrack
	{
		FName Group;
		bool bInit = false;
		FVector Start = FVector::ZeroVector;
		FVector Prev = FVector::ZeroVector;
		FVector Pos = FVector::ZeroVector;
		bool bCorridor = false;
		bool bAroundGap = false;
		bool bSiloGap = false;
		bool bSiloNorth = false;
		bool bSiloSouth = false;
		double MaxDeviation = 0.0;
		int32 StaticViolations = 0;
	};

	struct FDevWait
	{
		uint64 Sequence = 0;
		double Start = 0.0;
		double End = -1.0;
		bool bDone = false;
		ERTSSquadOrderResult Result = ERTSSquadOrderResult::StaleSequence;
		FName Member;
	};

	struct FDevYieldTrack
	{
		FVector Home = FVector::ZeroVector;
		FVector PrevPos = FVector::ZeroVector;
		bool bPrevValid = false;
		bool bWasDisplaced = false;
		bool bReturnedOnce = false;
		int32 Retriggers = 0;
		int32 SideSwitches = 0;
		int32 LastSide = 0;
		double MaxDisplacement = 0.0;
		double HomeError = 0.0;
		double MaxFrameStep = 0.0;
		double MaxStepRate = 0.0;
	};

	struct FDevState
	{
		bool bActive = false;
		EDevScenario Scenario = EDevScenario::None;
		FString Label;
		int32 Arg = 0;
		TWeakObjectPtr<UWorld> World;
		TWeakObjectPtr<URTSSquadMovementSubsystem> System;
		double Elapsed = 0.0;
		double PhaseStart = 0.0;
		int32 Phase = 0;
		TMap<FName, FDevTrack> Tracks;
		TMap<FName, FDevWait> Waits;
		double MinPairDistance = 1.e9;
		int32 SeparationViolations = 0;
		int32 StaticViolations = 0;
		int32 SetupWarnings = 0;
		TArray<uint64> TrackedSequences;
		uint64 OldSequences[3] = {0, 0, 0};
		uint64 MidSequences[3] = {0, 0, 0};
		uint64 FinalSequences[3] = {0, 0, 0};
		int32 ReplacedChecks[2] = {0, 0};
		ERTSSquadOrderResult StaleResult = ERTSSquadOrderResult::Arrived;
		int32 AcceptedCount = 0;
		int32 QueuedCount = 0;
		int32 OverflowCode = -1;
		int32 StopCode = -1;
		int32 InvalidMatched = 0;
		int32 InvalidTotal = 0;
		FString InvalidDigest;
		TMap<FName, FVector> StopSnapshot;
		int32 WaiterGroupIndex = 0;
		TMap<FName, FDevYieldTrack> YieldTracks;
		double YieldMoverEnd = -1.0;
		double YieldReturnAt = -1.0;
		double YieldArrivalTime = -1.0;
		ERTSSquadOrderResult YieldMoverResult = ERTSSquadOrderResult::StaleSequence;
		FName RetreatGroup;
		uint64 RetreatSequence = 0;
		int32 RetreatAcceptCode = -1;
		int32 RetreatQueuedCancelled = 0;
		int32 RetreatProtectedMatched = 0;
		int32 RetreatProtectedTotal = 0;
		int32 RetreatUnlockedCode = -1;
		int32 RetreatStopCode = -1;
		ERTSSquadOrderResult RetreatResult = ERTSSquadOrderResult::StaleSequence;
		bool bRetreatActiveSeen = false;
		bool bRetreatEndedUnlocked = false;
		double RetreatArrivalTime = -1.0;
	};

	FDevState GDev;
	TMap<TWeakObjectPtr<AActor>, FTransform> GDevHomes;
	TWeakObjectPtr<UWorld> GDevHomesWorld;

	void DevPrint(UWorld* World, const FString& Text)
	{
		if (World)
		{
			UKismetSystemLibrary::PrintString(World, Text, false, true);
		}
	}

	bool DevIsTerminal(ERTSSquadOrderResult Result)
	{
		switch (Result)
		{
		case ERTSSquadOrderResult::Arrived:
		case ERTSSquadOrderResult::Stopped:
		case ERTSSquadOrderResult::Cancelled:
		case ERTSSquadOrderResult::Replaced:
		case ERTSSquadOrderResult::UnknownGroup:
		case ERTSSquadOrderResult::NoMembers:
		case ERTSSquadOrderResult::Paused:
		case ERTSSquadOrderResult::Unsupported:
		case ERTSSquadOrderResult::InvalidTarget:
		case ERTSSquadOrderResult::InvalidParameters:
		case ERTSSquadOrderResult::StaleSequence:
		case ERTSSquadOrderResult::Protected:
		case ERTSSquadOrderResult::QueueFull:
		case ERTSSquadOrderResult::NoSpace:
		case ERTSSquadOrderResult::NoPath:
		case ERTSSquadOrderResult::Stalled:
		case ERTSSquadOrderResult::TimedOut:
		case ERTSSquadOrderResult::TargetLost:
		case ERTSSquadOrderResult::Terminal:
			return true;
		default:
			return false;
		}
	}

	void DevSaveHomes(URTSSquadMovementSubsystem& System)
	{
		GDevHomes.Reset();
		for (FName Group : GDevGroups)
		{
			for (const FRTSSquadMemberState& Member : System.GetMembers(Group))
			{
				if (AActor* Actor = Member.Actor.Get())
				{
					GDevHomes.Add(Actor, Actor->GetActorTransform());
				}
			}
		}
		GDevHomesWorld = System.GetWorld();
	}

	void DevRestoreHomes()
	{
		for (auto& Pair : GDevHomes)
		{
			if (AActor* Actor = Pair.Key.Get(); Actor && IsValid(Actor))
			{
				Actor->SetActorLocationAndRotation(Pair.Value.GetLocation(), Pair.Value.GetRotation(), false, nullptr, ETeleportType::TeleportPhysics);
			}
		}
	}

	void DevPlaceGroup(URTSSquadMovementSubsystem& System, FName Group, const FVector& Center, double YawDeg)
	{
		UWorld* World = System.GetWorld();
		const double Yaw = FMath::DegreesToRadians(YawDeg);
		const FVector Forward(FMath::Cos(Yaw), FMath::Sin(Yaw), 0.0);
		const FVector Right(-Forward.Y, Forward.X, 0.0);
		const TArray<FRTSSquadMemberState> Members = System.GetMembers(Group);
		for (int32 I = 0; I < Members.Num(); ++I)
		{
			AActor* Actor = Members[I].Actor.Get();
			if (!Actor)
			{
				continue;
			}
			const int32 Row = I / 3;
			const int32 Col = I % 3;
			const FVector XY = Center + ((Col - 1) * 540.0 + (Row - 0.5) * 135.0) * Right + (Row - 0.5) * 640.0 * Forward;
			FVector Feet;
			if (!World || !FRTSFormationPlanner::ProjectGround(*World, FVector(XY.X, XY.Y, 6.0), 400.0, Feet) || !FRTSFormationPlanner::IsClear(*World, Feet))
			{
				++GDev.SetupWarnings;
				continue;
			}
			Actor->SetActorLocationAndRotation(Feet, FRotator(0.0, YawDeg, 0.0), false, nullptr, ETeleportType::TeleportPhysics);
		}
	}

	FRTSSquadFeedback DevMove(URTSSquadMovementSubsystem& System, FName Group, const FVector& Destination, ERTSFormation Formation, float Timeout, bool bQueue = false)
	{
		FRTSSquadOrder Order;
		Order.Type = ERTSSquadOrderType::Move;
		Order.Source = ERTSSquadOrderSource::Player;
		Order.Destination = Destination;
		Order.Formation = Formation;
		Order.Speed = 520.0f;
		Order.TimeoutSeconds = Timeout;
		Order.bQueue = bQueue;
		return System.SubmitOrder(Group, Order);
	}

	void DevTrackWait(FName Group, const FRTSSquadFeedback& Feedback, double Now)
	{
		if (Feedback.Result == ERTSSquadOrderResult::Accepted || Feedback.Result == ERTSSquadOrderResult::Queued)
		{
			FDevWait Wait;
			Wait.Sequence = Feedback.Sequence;
			Wait.Start = Now;
			GDev.Waits.Add(Group, Wait);
		}
	}

	struct FDevEval
	{
		int32 Members = 0;
		int32 Arrived = 0;
		int32 Slotted = 0;
		double MaxError = 0.0;
		int32 DuplicateSlots = 0;
		double MinSlotSeparation = 1.e9;
		FString Results;
	};

	FDevEval DevEvaluate(URTSSquadMovementSubsystem& System, TConstArrayView<FName> Groups)
	{
		FDevEval Eval;
		TArray<FVector> Slots;
		for (FName Group : Groups)
		{
			const TArray<FRTSSquadMemberState> Members = System.GetMembers(Group);
			for (const FRTSSquadMemberState& Member : Members)
			{
				++Eval.Members;
				Eval.Arrived += Member.bArrived ? 1 : 0;
				if (Member.Slot.IsSet() && Member.Actor.IsValid())
				{
					++Eval.Slotted;
					Eval.MaxError = FMath::Max(Eval.MaxError, FVector::Dist(Member.Actor->GetActorLocation(), *Member.Slot));
					Slots.Add(*Member.Slot);
				}
			}
		}
		for (int32 A = 0; A < Slots.Num(); ++A)
		{
			for (int32 B = A + 1; B < Slots.Num(); ++B)
			{
				const double D = FVector::Dist(Slots[A], Slots[B]);
				Eval.MinSlotSeparation = FMath::Min(Eval.MinSlotSeparation, D);
				Eval.DuplicateSlots += D < 1.0 ? 1 : 0;
			}
		}
		return Eval;
	}

	FString DevWaitDigest()
	{
		FString Out;
		for (FName Group : GDevGroups)
		{
			if (const FDevWait* Wait = GDev.Waits.Find(Group))
			{
				Out += FString::Printf(TEXT("%s:%d%s@%.2f "), *Group.ToString().Right(2), int32(Wait->Result), Wait->Member.IsNone() ? TEXT("") : *FString::Printf(TEXT("(%s)"), *Wait->Member.ToString().Right(2)), Wait->End >= 0.0 ? Wait->End - Wait->Start : -1.0);
			}
		}
		return Out;
	}

	void DevStopAll(URTSSquadMovementSubsystem& System)
	{
		for (FName Group : GDevGroups)
		{
			FRTSSquadOrder Order;
			Order.Type = ERTSSquadOrderType::Stop;
			System.SubmitOrder(Group, Order);
		}
	}

	void DevResetScenario(EDevScenario Scenario, const FString& Label, int32 Arg)
	{
		GDev.Waits.Reset();
		GDev.Tracks.Reset();
		GDev.MinPairDistance = 1.e9;
		GDev.SeparationViolations = 0;
		GDev.StaticViolations = 0;
		GDev.SetupWarnings = 0;
		GDev.TrackedSequences.Reset();
		GDev.Elapsed = 0.0;
		GDev.PhaseStart = 0.0;
		GDev.Phase = 0;
		GDev.Scenario = Scenario;
		GDev.Label = Label;
		GDev.Arg = Arg;
		GDev.ReplacedChecks[0] = GDev.ReplacedChecks[1] = 0;
		GDev.AcceptedCount = 0;
		GDev.QueuedCount = 0;
		GDev.OverflowCode = -1;
		GDev.StopCode = -1;
		GDev.InvalidMatched = 0;
		GDev.InvalidTotal = 0;
		GDev.InvalidDigest.Reset();
		GDev.StopSnapshot.Reset();
		GDev.YieldTracks.Reset();
		GDev.YieldMoverEnd = -1.0;
		GDev.YieldReturnAt = -1.0;
		GDev.YieldArrivalTime = -1.0;
		GDev.YieldMoverResult = ERTSSquadOrderResult::StaleSequence;
		GDev.RetreatGroup = NAME_None;
		GDev.RetreatSequence = 0;
		GDev.RetreatAcceptCode = -1;
		GDev.RetreatQueuedCancelled = 0;
		GDev.RetreatProtectedMatched = 0;
		GDev.RetreatProtectedTotal = 0;
		GDev.RetreatUnlockedCode = -1;
		GDev.RetreatStopCode = -1;
		GDev.RetreatResult = ERTSSquadOrderResult::StaleSequence;
		GDev.bRetreatActiveSeen = false;
		GDev.bRetreatEndedUnlocked = false;
		GDev.RetreatArrivalTime = -1.0;
	}

	void DevFinish(UWorld* World, const FString& Summary, bool bPass)
	{
		DevPrint(World, FString::Printf(TEXT("RTS TEST %s %s %s"), *GDev.Label, bPass ? TEXT("PASS") : TEXT("FAIL"), *Summary));
		RTSNavLab::PrintReport(World, TEXT("TEST"));
		GDev.bActive = false;
	}

	int32 DevCountReplaced(URTSSquadMovementSubsystem& System, FName Group, uint64 Sequence)
	{
		int32 Count = 0;
		for (const FRTSSquadFeedback& Entry : System.GetRecentFeedback())
		{
			if (Entry.Group == Group && Entry.Sequence == Sequence && Entry.Result == ERTSSquadOrderResult::Replaced)
			{
				++Count;
			}
		}
		return Count;
	}

	void DevUpdateMetrics(URTSSquadMovementSubsystem& System, UWorld* World, float DeltaTime)
	{
		struct FPos
		{
			FName Group;
			FName Key;
			FVector Position;
		};
		TArray<FPos, TInlineAllocator<18>> Positions;
		for (FName Group : GDevGroups)
		{
			for (const FRTSSquadMemberState& Member : System.GetMembers(Group))
			{
				const AActor* Actor = Member.Actor.Get();
				if (!Actor)
				{
					continue;
				}
				const FVector Pos = Actor->GetActorLocation();
				Positions.Add({Group, Member.Key, Pos});
				FDevTrack& Track = GDev.Tracks.FindOrAdd(Member.Key);
				Track.Group = Group;
				if (!Track.bInit)
				{
					Track.bInit = true;
					Track.Start = Track.Prev = Track.Pos = Pos;
				}
				Track.Pos = Pos;
				if (World && !FRTSFormationPlanner::IsClear(*World, Pos))
				{
					++Track.StaticViolations;
					++GDev.StaticViolations;
				}
				if (GDev.Scenario == EDevScenario::Gap)
				{
					if (Pos.X >= 3680.0 && Pos.X <= 3840.0 && Pos.Y >= 2470.0 && Pos.Y <= 4130.0)
					{
						Track.bCorridor = true;
					}
					if (Pos.Y >= 2000.0 && Pos.Y <= 4500.0 && (Pos.X < 1650.0 || Pos.X > 5370.0))
					{
						Track.bAroundGap = true;
					}
				}
				else if (GDev.Scenario == EDevScenario::Silo)
				{
					if (Pos.X > 4460.0 && Pos.X < 4680.0 && Pos.Y > -2070.0 && Pos.Y < -1370.0)
					{
						Track.bSiloGap = true;
					}
					if (Pos.X >= 3760.0 && Pos.X <= 5380.0 && Pos.Y > -1370.0)
					{
						Track.bSiloNorth = true;
					}
					if (Pos.X >= 3760.0 && Pos.X <= 5380.0 && Pos.Y < -2070.0)
					{
						Track.bSiloSouth = true;
					}
				}
				else if (GDev.Scenario == EDevScenario::Column && Group == GDevGroups[0])
				{
					Track.MaxDeviation = FMath::Max(Track.MaxDeviation, FMath::Abs(Pos.Y + 5800.0));
				}
				else if (GDev.Scenario == EDevScenario::Yield && Group == GDevGroups[1])
				{
					if (FDevYieldTrack* YT = GDev.YieldTracks.Find(Member.Key))
					{
						if (YT->bPrevValid)
						{
							// Standby movement is planar; vertical ground snapping is not travel speed.
							const double StepLen = FVector::Dist2D(Pos, YT->PrevPos);
							YT->MaxFrameStep = FMath::Max(YT->MaxFrameStep, StepLen);
							if (DeltaTime > 0.0f)
							{
								YT->MaxStepRate = FMath::Max(YT->MaxStepRate, StepLen / DeltaTime);
							}
						}
						const double Disp = FVector::Dist2D(Pos, YT->Home);
						if (Disp > 60.0)
						{
							const int32 Side = (Pos.Y - YT->Home.Y) >= 0.0 ? 1 : -1;
							if (YT->LastSide != 0 && Side != YT->LastSide)
							{
								++YT->SideSwitches;
							}
							YT->LastSide = Side;
							if (YT->bReturnedOnce)
							{
								++YT->Retriggers;
								YT->bReturnedOnce = false;
							}
						}
						if (Disp > 80.0)
						{
							YT->bWasDisplaced = true;
						}
						if (Disp < 25.0 && YT->bWasDisplaced)
						{
							YT->bReturnedOnce = true;
						}
						YT->MaxDisplacement = FMath::Max(YT->MaxDisplacement, Disp);
						YT->HomeError = Disp;
						YT->PrevPos = Pos;
						YT->bPrevValid = true;
					}
				}
				Track.Prev = Pos;
			}
		}
		for (int32 A = 0; A < Positions.Num(); ++A)
		{
			for (int32 B = A + 1; B < Positions.Num(); ++B)
			{
				const double D = FVector::Dist2D(Positions[A].Position, Positions[B].Position);
				if (FMath::Abs(Positions[A].Position.Z - Positions[B].Position.Z) <= 140.0)
				{
					GDev.MinPairDistance = FMath::Min(GDev.MinPairDistance, D);
					if (D < GDevBodySeparation - 1.0)
					{
						++GDev.SeparationViolations;
					}
				}
			}
		}
	}

	void DevUpdateWaits(URTSSquadMovementSubsystem& System)
	{
		const TArray<FRTSSquadFeedback> Recent = System.GetRecentFeedback();
		for (TPair<FName, FDevWait>& Pair : GDev.Waits)
		{
			if (Pair.Value.bDone)
			{
				continue;
			}
			for (const FRTSSquadFeedback& Entry : Recent)
			{
				if (Entry.Group == Pair.Key && Entry.Sequence == Pair.Value.Sequence && DevIsTerminal(Entry.Result)
					&& Entry.Result != ERTSSquadOrderResult::Replaced && Entry.Result != ERTSSquadOrderResult::Cancelled)
				{
					Pair.Value.bDone = true;
					Pair.Value.End = GDev.Elapsed;
					Pair.Value.Result = Entry.Result;
					Pair.Value.Member = Entry.Member;
					break;
				}
			}
		}
	}

	bool DevAllWaitsDone()
	{
		for (const TPair<FName, FDevWait>& Pair : GDev.Waits)
		{
			if (!Pair.Value.bDone)
			{
				return false;
			}
		}
		return !GDev.Waits.IsEmpty();
	}
}

static void ResetSquadDevProbe()
{
	GDev.bActive = false;
	GDev.Waits.Reset();
	GDev.Tracks.Reset();
	GDevHomes.Reset();
	GDevHomesWorld.Reset();
}

static void StartSquadDevProbe(URTSSquadMovementSubsystem& System, const TArray<FString>& Args)
{
	UWorld* World = System.GetWorld();
	if (!World || Args.Num() < 2)
	{
		return;
	}
	DevStopAll(System);
	const FString Name = Args[1].ToLower();
	const int32 Arg = Args.Num() >= 3 ? FCString::Atoi(*Args[2]) : 0;

	if (Name == TEXT("gap"))
	{
		DevResetScenario(EDevScenario::Gap, TEXT("gap"), Arg);
		DevPlaceGroup(System, GDevGroups[0], FVector(3760, 1200, 6), 90.0);
		DevPlaceGroup(System, GDevGroups[1], FVector(3760, 200, 6), 90.0);
		DevPlaceGroup(System, GDevGroups[2], FVector(3760, -800, 6), 90.0);
		const FVector Dests[3] = {FVector(3760, 5000, 6), FVector(3760, 5900, 6), FVector(3760, 6800, 6)};
		for (int32 I = 0; I < 3; ++I)
		{
			const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[I], Dests[I], ERTSFormation::Compact, 30.0f);
			DevTrackWait(GDevGroups[I], Fb, 0.0);
		}
		GDev.Phase = 1;
	}
	else if (Name == TEXT("silo"))
	{
		DevResetScenario(EDevScenario::Silo, TEXT("silo"), Arg);
		DevPlaceGroup(System, GDevGroups[0], FVector(3050, -1750, 6), 0.0);
		DevPlaceGroup(System, GDevGroups[1], FVector(3050, -350, 6), 0.0);
		DevPlaceGroup(System, GDevGroups[2], FVector(3400, 1300, 6), 0.0);
		for (int32 I = 0; I < 3; ++I)
		{
			const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[I], FVector(6400, -1720, 6), ERTSFormation::Compact, 30.0f);
			DevTrackWait(GDevGroups[I], Fb, 0.0);
		}
		GDev.Phase = 1;
	}
	else if (Name == TEXT("cross"))
	{
		DevResetScenario(EDevScenario::Cross, TEXT("cross"), Arg);
		DevPlaceGroup(System, GDevGroups[0], FVector(-2800, -1500, 6), 0.0);
		DevPlaceGroup(System, GDevGroups[1], FVector(-800, -1500, 6), 0.0);
		DevPlaceGroup(System, GDevGroups[2], FVector(-1800, -2800, 6), 90.0);
		const FVector Dests[3] = {FVector(-800, -1500, 6), FVector(-2800, -1500, 6), FVector(-1800, -500, 6)};
		for (int32 I = 0; I < 3; ++I)
		{
			const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[I], Dests[I], ERTSFormation::Compact, 25.0f);
			DevTrackWait(GDevGroups[I], Fb, 0.0);
		}
		GDev.Phase = 1;
	}
	else if (Name == TEXT("reorder"))
	{
		DevResetScenario(EDevScenario::Reorder, TEXT("reorder"), Arg);
		for (int32 I = 0; I < 3; ++I)
		{
			const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[I], FVector(-800, -3600, 6), ERTSFormation::Compact, 30.0f);
			GDev.OldSequences[I] = Fb.Sequence;
			GDev.AcceptedCount += Fb.Result == ERTSSquadOrderResult::Accepted ? 1 : 0;
		}
		GDev.Phase = 0;
	}
	else if (Name == TEXT("queue"))
	{
		DevResetScenario(EDevScenario::Queue, TEXT("queue"), Arg);
		const FRTSSquadFeedback Active = DevMove(System, GDevGroups[0], FVector(-800, -5200, 6), ERTSFormation::Compact, 30.0f);
		GDev.AcceptedCount = Active.Result == ERTSSquadOrderResult::Accepted ? 1 : 0;
		GDev.TrackedSequences.Add(Active.Sequence);
		for (int32 I = 0; I < URTSSquadMovementSubsystem::QueueCapacity; ++I)
		{
			const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[0], FVector(-1200, -5200, 6), ERTSFormation::Compact, 30.0f, true);
			GDev.QueuedCount += Fb.Result == ERTSSquadOrderResult::Queued ? 1 : 0;
			GDev.TrackedSequences.Add(Fb.Sequence);
		}
		const FRTSSquadFeedback Overflow = DevMove(System, GDevGroups[0], FVector(-1200, -5200, 6), ERTSFormation::Compact, 30.0f, true);
		GDev.OverflowCode = int32(Overflow.Result);
		GDev.Phase = 1;
	}
	else if (Name == TEXT("formation"))
	{
		const ERTSFormation Formation = ERTSFormation(FMath::Clamp(Arg, 0, 3));
		const TCHAR* Names[] = {TEXT("Compact"), TEXT("Line"), TEXT("Column"), TEXT("Loose")};
		DevResetScenario(EDevScenario::Formation, FString::Printf(TEXT("formation%d_%s"), Arg, Names[FMath::Clamp(Arg, 0, 3)]), Arg);
		const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[0], FVector(-1000, -5800, 6), Formation, 30.0f);
		DevTrackWait(GDevGroups[0], Fb, 0.0);
		GDev.Phase = 1;
	}
	else if (Name == TEXT("invalid"))
	{
		DevResetScenario(EDevScenario::Invalid, TEXT("invalid"), Arg);
		const auto Check = [&](const TCHAR* Tag, FRTSSquadFeedback Fb, ERTSSquadOrderResult Expected, FName Group = GDevGroups[0])
		{
			++GDev.InvalidTotal;
			GDev.InvalidMatched += Fb.Result == Expected ? 1 : 0;
			GDev.InvalidDigest += FString::Printf(TEXT("%s=%d/%d "), Tag, int32(Fb.Result), int32(Expected));
		};
		Check(TEXT("offmap"), DevMove(System, GDevGroups[0], FVector(9500, 0, 6), ERTSFormation::Compact, 30.0f), ERTSSquadOrderResult::InvalidTarget);
		Check(TEXT("tower"), DevMove(System, GDevGroups[0], FVector(2650, 3420, 6), ERTSFormation::Compact, 30.0f), ERTSSquadOrderResult::InvalidTarget);
		Check(TEXT("roof"), DevMove(System, GDevGroups[0], FVector(4620, 3030, 820), ERTSFormation::Compact, 30.0f), ERTSSquadOrderResult::InvalidTarget);
		Check(TEXT("plinth"), DevMove(System, GDevGroups[0], FVector(135, 135, 6), ERTSFormation::Compact, 30.0f), ERTSSquadOrderResult::InvalidTarget);
		{
			FRTSSquadOrder Order;
			Order.Type = ERTSSquadOrderType::Move;
			Order.Destination = FVector(-1200, -5200, 6);
			Order.Speed = 0.0f;
			Check(TEXT("speed0"), System.SubmitOrder(GDevGroups[0], Order), ERTSSquadOrderResult::InvalidParameters);
			Order.Speed = 520.0f;
			Order.Formation = ERTSFormation(9);
			Check(TEXT("form9"), System.SubmitOrder(GDevGroups[0], Order), ERTSSquadOrderResult::InvalidParameters);
			Order.Formation = ERTSFormation::Compact;
			Order.Type = ERTSSquadOrderType::Attack;
			Check(TEXT("attack"), System.SubmitOrder(GDevGroups[0], Order), ERTSSquadOrderResult::InvalidTarget);
			Order.Type = ERTSSquadOrderType::Move;
			Check(TEXT("unknown"), System.SubmitOrder(TEXT("P01_02_Group_99"), Order), ERTSSquadOrderResult::UnknownGroup);
		}
		const FRTSSquadFeedback Valid = DevMove(System, GDevGroups[0], FVector(-1200, -5200, 6), ERTSFormation::Compact, 30.0f);
		GDev.FinalSequences[0] = Valid.Sequence;
		DevTrackWait(GDevGroups[0], Valid, 0.0);
		Check(TEXT("after_valid"), DevMove(System, GDevGroups[0], FVector(2650, 3420, 6), ERTSFormation::Compact, 30.0f), ERTSSquadOrderResult::InvalidTarget);
		GDev.Phase = 1;
	}
	else if (Name == TEXT("column"))
	{
		DevResetScenario(EDevScenario::Column, TEXT("column"), Arg);
		DevPlaceGroup(System, GDevGroups[0], FVector(-2000, -5800, 6), 0.0);
		DevPlaceGroup(System, GDevGroups[1], FVector(0, -5800, 6), 0.0);
		const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[0], FVector(1800, -5800, 6), ERTSFormation::Column, 30.0f);
		DevTrackWait(GDevGroups[0], Fb, 0.0);
		GDev.Phase = 1;
	}
	else if (Name == TEXT("yield"))
	{
		DevResetScenario(EDevScenario::Yield, TEXT("yield"), Arg);
		DevPlaceGroup(System, GDevGroups[0], FVector(-2200, -5800, 6), 0.0);
		DevPlaceGroup(System, GDevGroups[1], FVector(-100, -5800, 6), 0.0);
		for (const FRTSSquadMemberState& Member : System.GetMembers(GDevGroups[1]))
		{
			if (const AActor* Actor = Member.Actor.Get())
			{
				FDevYieldTrack Track;
				Track.Home = Actor->GetActorLocation();
				Track.PrevPos = Track.Home;
				Track.bPrevValid = true;
				GDev.YieldTracks.Add(Member.Key, Track);
			}
		}
		const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[0], FVector(1400, -5800, 6), ERTSFormation::Compact, 30.0f);
		DevTrackWait(GDevGroups[0], Fb, 0.0);
		GDev.Phase = 1;
	}
	else if (Name == TEXT("retreat"))
	{
		DevResetScenario(EDevScenario::Retreat, TEXT("retreat"), Arg);
		FName RetreatGroup = GDevGroups[0];
		for (const FName Candidate : {GDevGroups[0], GDevGroups[1], GDevGroups[2], FName(TEXT("P02_Combat_G1")), FName(TEXT("P02_Combat_G2")), FName(TEXT("P02_Combat_G3"))})
		{
			if (!System.GetMembers(Candidate).IsEmpty())
			{
				RetreatGroup = Candidate;
				break;
			}
		}
		GDev.RetreatGroup = RetreatGroup;
		System.SetSquadSpeedScale(1.0f);
		System.SetSquadSpeedScale(RetreatGroup, 1.0f);
		DevPlaceGroup(System, RetreatGroup, FVector(-2000, -5800, 6), 0.0);
		const FRTSSquadFeedback Active = DevMove(System, RetreatGroup, FVector(-1200, -5800, 6), ERTSFormation::Compact, 20.0f);
		GDev.AcceptedCount = Active.Result == ERTSSquadOrderResult::Accepted ? 1 : 0;
		GDev.TrackedSequences.Add(Active.Sequence);
		for (int32 I = 0; I < 3; ++I)
		{
			const FRTSSquadFeedback Fb = DevMove(System, RetreatGroup, FVector(-1000, -5800, 6), ERTSFormation::Compact, 20.0f, true);
			GDev.QueuedCount += Fb.Result == ERTSSquadOrderResult::Queued ? 1 : 0;
			GDev.TrackedSequences.Add(Fb.Sequence);
		}
		GDev.Phase = 0;
	}
	else
	{
		DevPrint(World, FString::Printf(TEXT("RTS TEST %s FAIL unknown scenario (gap|silo|cross|reorder|queue|formation <0..3>|invalid|column|yield|retreat)"), *Name));
		return;
	}
	GDev.World = World;
	GDev.System = &System;
	GDev.bActive = true;
}

static void TickSquadDevProbe(URTSSquadMovementSubsystem& System, float DeltaTime)
{
	if (!GDev.bActive || GDev.System.Get() != &System)
	{
		return;
	}
	UWorld* World = System.GetWorld();
	if (!World)
	{
		return;
	}
	GDev.Elapsed += DeltaTime;
	DevUpdateMetrics(System, World, DeltaTime);
	DevUpdateWaits(System);
	const double PhaseElapsed = GDev.Elapsed - GDev.PhaseStart;
	const TConstArrayView<FName> AllGroups = MakeArrayView(GDevGroups);

	switch (GDev.Scenario)
	{
	case EDevScenario::Gap:
	{
		if (DevAllWaitsDone() || GDev.Elapsed > 34.0)
		{
			const FDevEval Eval = DevEvaluate(System, AllGroups);
			int32 Through = 0, Around = 0;
			for (const TPair<FName, FDevTrack>& Pair : GDev.Tracks)
			{
				Through += Pair.Value.bCorridor ? 1 : 0;
				Around += (!Pair.Value.bCorridor && Pair.Value.bAroundGap) ? 1 : 0;
			}
			bool bArrived = GDev.Waits.Num() == 3;
			double MaxTime = 0.0;
			for (const TPair<FName, FDevWait>& Pair : GDev.Waits)
			{
				bArrived &= Pair.Value.bDone && Pair.Value.Result == ERTSSquadOrderResult::Arrived;
				MaxTime = FMath::Max(MaxTime, Pair.Value.End >= 0.0 ? Pair.Value.End : 999.0);
			}
			const bool bPass = bArrived && Eval.Arrived == 18 && Eval.MaxError <= 100.0 && Through == 18 && Around == 0
				&& GDev.MinPairDistance >= 259.0 && GDev.SeparationViolations == 0 && GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			FString Dbg;
			if (!bPass)
			{
				for (const TPair<FName, FDevTrack>& Pair : GDev.Tracks)
				{
					Dbg += FString::Printf(TEXT("%s:%.0f,%.0f "), *Pair.Key.ToString().Right(2), Pair.Value.Pos.X, Pair.Value.Pos.Y);
				}
			}
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f through=%d around=%d minSep=%.1f sepViol=%d staticViol=%d setupWarn=%d results=%s dbg=%s"),
				MaxTime, Eval.MaxError, Through, Around, GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, GDev.SetupWarnings, *DevWaitDigest(), *Dbg), bPass);
		}
		break;
	}
	case EDevScenario::Silo:
	{
		if (DevAllWaitsDone() || GDev.Elapsed > 34.0)
		{
			const FDevEval Eval = DevEvaluate(System, AllGroups);
			int32 GapEntered = 0, North = 0, South = 0;
			for (const TPair<FName, FDevTrack>& Pair : GDev.Tracks)
			{
				GapEntered += Pair.Value.bSiloGap ? 1 : 0;
				North += (!Pair.Value.bSiloGap && Pair.Value.bSiloNorth) ? 1 : 0;
				South += (!Pair.Value.bSiloGap && Pair.Value.bSiloSouth) ? 1 : 0;
			}
			bool bArrived = GDev.Waits.Num() == 3;
			double MaxTime = 0.0;
			for (const TPair<FName, FDevWait>& Pair : GDev.Waits)
			{
				bArrived &= Pair.Value.bDone && Pair.Value.Result == ERTSSquadOrderResult::Arrived;
				MaxTime = FMath::Max(MaxTime, Pair.Value.End >= 0.0 ? Pair.Value.End : 999.0);
			}
			const bool bPass = bArrived && Eval.Arrived == 18 && Eval.MaxError <= 100.0 && GapEntered == 0 && (North + South) == 18
				&& GDev.MinPairDistance >= 259.0 && GDev.SeparationViolations == 0 && GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f gapEntered=%d aroundNorth=%d aroundSouth=%d minSep=%.1f sepViol=%d staticViol=%d setupWarn=%d results=%s"),
				MaxTime, Eval.MaxError, GapEntered, North, South, GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, GDev.SetupWarnings, *DevWaitDigest()), bPass);
		}
		break;
	}
	case EDevScenario::Cross:
	{
		if (DevAllWaitsDone() || GDev.Elapsed > 29.0)
		{
			const FDevEval Eval = DevEvaluate(System, AllGroups);
			bool bArrived = GDev.Waits.Num() == 3;
			double MaxTime = 0.0;
			for (const TPair<FName, FDevWait>& Pair : GDev.Waits)
			{
				bArrived &= Pair.Value.bDone && Pair.Value.Result == ERTSSquadOrderResult::Arrived;
				MaxTime = FMath::Max(MaxTime, Pair.Value.End >= 0.0 ? Pair.Value.End : 999.0);
			}
			const bool bPass = bArrived && Eval.Arrived == 18 && Eval.MaxError <= 100.0 && Eval.MinSlotSeparation >= 300.0 && Eval.DuplicateSlots == 0
				&& MaxTime <= 20.0 && GDev.MinPairDistance >= 259.0 && GDev.SeparationViolations == 0 && GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f minSlotSep=%.1f dup=%d minSep=%.1f sepViol=%d staticViol=%d setupWarn=%d results=%s"),
				MaxTime, Eval.MaxError, Eval.MinSlotSeparation, Eval.DuplicateSlots, GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, GDev.SetupWarnings, *DevWaitDigest()), bPass);
		}
		break;
	}
	case EDevScenario::Reorder:
	{
		if (GDev.Phase == 0 && PhaseElapsed >= 0.8)
		{
			GDev.AcceptedCount = 0;
			for (int32 I = 0; I < 3; ++I)
			{
				const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[I], FVector(-1500, -2900, 6), ERTSFormation::Compact, 30.0f);
				GDev.MidSequences[I] = Fb.Sequence;
				GDev.AcceptedCount += Fb.Result == ERTSSquadOrderResult::Accepted ? 1 : 0;
				GDev.ReplacedChecks[0] += DevCountReplaced(System, GDevGroups[I], GDev.OldSequences[I]);
			}
			GDev.Phase = 1;
			GDev.PhaseStart = GDev.Elapsed;
		}
		else if (GDev.Phase == 1 && PhaseElapsed >= 0.8)
		{
			for (int32 I = 0; I < 3; ++I)
			{
				const FRTSSquadFeedback Fb = DevMove(System, GDevGroups[I], FVector(-2522.382, -2669.245, 6), ERTSFormation::Compact, 30.0f);
				GDev.FinalSequences[I] = Fb.Sequence;
				GDev.AcceptedCount += Fb.Result == ERTSSquadOrderResult::Accepted ? 1 : 0;
				GDev.ReplacedChecks[1] += DevCountReplaced(System, GDevGroups[I], GDev.MidSequences[I]);
				DevTrackWait(GDevGroups[I], Fb, GDev.Elapsed);
			}
			FRTSSquadOrder Late;
			Late.Type = ERTSSquadOrderType::Move;
			Late.Destination = FVector(-800, -3600, 6);
			Late.Sequence = GDev.OldSequences[0];
			GDev.StaleResult = System.SubmitOrder(GDevGroups[0], Late).Result;
			GDev.Phase = 2;
			GDev.PhaseStart = GDev.Elapsed;
		}
		else if (GDev.Phase == 2 && (DevAllWaitsDone() || PhaseElapsed > 31.0))
		{
			const FDevEval Eval = DevEvaluate(System, AllGroups);
			bool bArrived = GDev.Waits.Num() == 3;
			double FinalTime = 0.0;
			for (const TPair<FName, FDevWait>& Pair : GDev.Waits)
			{
				bArrived &= Pair.Value.bDone && Pair.Value.Result == ERTSSquadOrderResult::Arrived;
				FinalTime = FMath::Max(FinalTime, Pair.Value.End >= 0.0 ? Pair.Value.End - Pair.Value.Start : 999.0);
			}
			const bool bPass = bArrived && Eval.Arrived == 18 && Eval.MaxError <= 100.0 && Eval.MinSlotSeparation >= 300.0 && Eval.DuplicateSlots == 0
				&& FinalTime <= 20.0 && GDev.ReplacedChecks[0] == 3 && GDev.ReplacedChecks[1] == 3 && GDev.StaleResult == ERTSSquadOrderResult::StaleSequence
				&& GDev.MinPairDistance >= 259.0 && GDev.SeparationViolations == 0 && GDev.StaticViolations == 0;
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f replacedA=%d replacedB=%d stale=%d minSep=%.1f sepViol=%d staticViol=%d results=%s"),
				FinalTime, Eval.MaxError, GDev.ReplacedChecks[0], GDev.ReplacedChecks[1], int32(GDev.StaleResult), GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, *DevWaitDigest()), bPass);
		}
		break;
	}
	case EDevScenario::Queue:
	{
		if (GDev.Phase == 1 && PhaseElapsed >= 0.5)
		{
			FRTSSquadOrder Stop;
			Stop.Type = ERTSSquadOrderType::Stop;
			Stop.Source = ERTSSquadOrderSource::Mission;
			GDev.StopCode = int32(System.SubmitOrder(GDevGroups[0], Stop).Result);
			for (const FRTSSquadMemberState& Member : System.GetMembers(GDevGroups[0]))
			{
				if (Member.Actor.IsValid())
				{
					GDev.StopSnapshot.Add(Member.Key, Member.Actor->GetActorLocation());
				}
			}
			GDev.Phase = 2;
			GDev.PhaseStart = GDev.Elapsed;
		}
		else if (GDev.Phase == 2 && PhaseElapsed >= 1.0)
		{
			int32 Cancelled = 0;
			int32 Leaked = 0;
			int32 ActiveStopped = 0;
			const TArray<FRTSSquadFeedback> Recent = System.GetRecentFeedback();
			for (const FRTSSquadFeedback& Entry : Recent)
			{
				if (Entry.Group != GDevGroups[0])
				{
					continue;
				}
				if (Entry.Sequence == GDev.TrackedSequences[0] && Entry.Result == ERTSSquadOrderResult::Stopped)
				{
					++ActiveStopped;
				}
				for (int32 I = 1; I < GDev.TrackedSequences.Num(); ++I)
				{
					if (Entry.Sequence == GDev.TrackedSequences[I])
					{
						if (Entry.Result == ERTSSquadOrderResult::Cancelled)
						{
							++Cancelled;
						}
						else if (Entry.Result != ERTSSquadOrderResult::Queued)
						{
							++Leaked;
						}
					}
				}
			}
			double MaxDrift = 0.0;
			for (const FRTSSquadMemberState& Member : System.GetMembers(GDevGroups[0]))
			{
				if (Member.Actor.IsValid() && GDev.StopSnapshot.Contains(Member.Key))
				{
					MaxDrift = FMath::Max(MaxDrift, FVector::Dist(Member.Actor->GetActorLocation(), GDev.StopSnapshot[Member.Key]));
				}
			}
			const bool bPass = GDev.AcceptedCount == 1 && GDev.QueuedCount == 8 && GDev.OverflowCode == int32(ERTSSquadOrderResult::QueueFull)
				&& GDev.StopCode == int32(ERTSSquadOrderResult::Stopped) && Cancelled == 8 && Leaked == 0 && ActiveStopped == 1 && MaxDrift <= 3.0
				&& GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			DevFinish(World, FString::Printf(TEXT("active=%d queued=%d overflow=%d stop=%d cancelled=%d leaked=%d activeStopped=%d drift=%.1f sepViol=%d staticViol=%d"),
				GDev.AcceptedCount, GDev.QueuedCount, GDev.OverflowCode, GDev.StopCode, Cancelled, Leaked, ActiveStopped, MaxDrift, GDev.SeparationViolations, GDev.StaticViolations), bPass);
		}
		break;
	}
	case EDevScenario::Formation:
	{
		if (DevAllWaitsDone() || GDev.Elapsed > 34.0)
		{
			const TConstArrayView<FName> Groups = MakeArrayView(GDevGroups, 1);
			const FDevEval Eval = DevEvaluate(System, Groups);
			bool bArrived = false;
			double ArrivalTime = 999.0;
			if (const FDevWait* Wait = GDev.Waits.Find(GDevGroups[0]))
			{
				bArrived = Wait->bDone && Wait->Result == ERTSSquadOrderResult::Arrived;
				ArrivalTime = Wait->End >= 0.0 ? Wait->End - Wait->Start : 999.0;
			}
			const bool bPass = bArrived && Eval.Arrived == 6 && Eval.Slotted == 6 && Eval.MaxError <= 100.0 && Eval.DuplicateSlots == 0
				&& Eval.MinSlotSeparation >= 300.0 && ArrivalTime <= 20.0 && GDev.MinPairDistance >= 259.0 && GDev.SeparationViolations == 0
				&& GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f slots=%d minSlotSep=%.1f dup=%d minSep=%.1f sepViol=%d staticViol=%d results=%s"),
				ArrivalTime, Eval.MaxError, Eval.Slotted, Eval.MinSlotSeparation, Eval.DuplicateSlots, GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, *DevWaitDigest()), bPass);
		}
		break;
	}
	case EDevScenario::Invalid:
	{
		if (DevAllWaitsDone() || GDev.Elapsed > 34.0)
		{
			const TConstArrayView<FName> Groups = MakeArrayView(GDevGroups, 1);
			const FDevEval Eval = DevEvaluate(System, Groups);
			bool bArrived = false;
			double ArrivalTime = 999.0;
			if (const FDevWait* Wait = GDev.Waits.Find(GDevGroups[0]))
			{
				bArrived = Wait->bDone && Wait->Result == ERTSSquadOrderResult::Arrived;
				ArrivalTime = Wait->End >= 0.0 ? Wait->End - Wait->Start : 999.0;
			}
			const bool bPass = bArrived && GDev.InvalidMatched == GDev.InvalidTotal && GDev.InvalidTotal == 9 && Eval.Arrived == 6 && Eval.MaxError <= 100.0
				&& ArrivalTime <= 20.0 && GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f invalid=%d/%d %ssepViol=%d staticViol=%d"),
				ArrivalTime, Eval.MaxError, GDev.InvalidMatched, GDev.InvalidTotal, *GDev.InvalidDigest, GDev.SeparationViolations, GDev.StaticViolations), bPass);
		}
		break;
	}
	case EDevScenario::Yield:
	{
		if (GDev.Phase == 1)
		{
			const FDevWait* Wait = GDev.Waits.Find(GDevGroups[0]);
			if ((Wait && Wait->bDone) || GDev.Elapsed > 34.0)
			{
				GDev.YieldMoverResult = Wait ? Wait->Result : ERTSSquadOrderResult::StaleSequence;
				GDev.YieldMoverEnd = Wait ? Wait->End : -1.0;
				GDev.YieldArrivalTime = (Wait && Wait->End >= 0.0) ? Wait->End - Wait->Start : 999.0;
				GDev.Phase = 2;
				GDev.PhaseStart = GDev.Elapsed;
			}
		}
		else if (GDev.Phase == 2)
		{
			bool bAllHome = GDev.YieldTracks.Num() == 6;
			for (const TPair<FName, FDevYieldTrack>& Pair : GDev.YieldTracks)
			{
				bAllHome &= Pair.Value.HomeError <= 20.0;
			}
			if (bAllHome && GDev.YieldReturnAt < 0.0)
			{
				GDev.YieldReturnAt = GDev.Elapsed;
			}
			if ((GDev.YieldReturnAt >= 0.0 && GDev.Elapsed - GDev.YieldReturnAt >= 0.4) || PhaseElapsed > 10.0)
			{
				const TConstArrayView<FName> Groups = MakeArrayView(GDevGroups, 1);
				const FDevEval Eval = DevEvaluate(System, Groups);
				int32 Yielded = 0, Returned = 0, SideSwitches = 0, Retriggers = 0;
				double MaxDisp = 0.0, MaxHomeErr = 0.0, MaxStepLen = 0.0, MaxStepRate = 0.0;
				for (const TPair<FName, FDevYieldTrack>& Pair : GDev.YieldTracks)
				{
					const FDevYieldTrack& T = Pair.Value;
					Yielded += T.MaxDisplacement >= 80.0 ? 1 : 0;
					Returned += (T.bWasDisplaced && T.HomeError <= 20.0) ? 1 : 0;
					SideSwitches += T.SideSwitches;
					Retriggers += T.Retriggers;
					MaxDisp = FMath::Max(MaxDisp, T.MaxDisplacement);
					MaxHomeErr = FMath::Max(MaxHomeErr, T.HomeError);
					MaxStepLen = FMath::Max(MaxStepLen, T.MaxFrameStep);
					MaxStepRate = FMath::Max(MaxStepRate, T.MaxStepRate);
				}
				const double ReturnDelay = (GDev.YieldReturnAt >= 0.0 && GDev.YieldMoverEnd >= 0.0) ? GDev.YieldReturnAt - GDev.YieldMoverEnd : 999.0;
				const bool bPass = GDev.YieldMoverResult == ERTSSquadOrderResult::Arrived && GDev.YieldArrivalTime <= 24.0
					&& Eval.Arrived == 6 && Eval.MaxError <= 100.0 && Yielded == 6 && Returned == 6
					&& MaxHomeErr <= 20.0 && ReturnDelay <= 8.0 && MaxStepRate <= 340.0
					&& SideSwitches == 0 && Retriggers == 0 && GDev.MinPairDistance >= 259.0
					&& GDev.SeparationViolations == 0 && GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
				DevFinish(World, FString::Printf(TEXT("arriveTime=%.2f moverResult=%d arrived=%d maxError=%.1f yielded=%d/6 maxDisp=%.1f returned=%d returnDelay=%.2f maxHomeErr=%.1f maxStep=%.1f stepRate=%.1f minSep=%.1f sepViol=%d staticViol=%d sideSw=%d retrig=%d setupWarn=%d results=%s"),
					GDev.YieldArrivalTime, int32(GDev.YieldMoverResult), Eval.Arrived, Eval.MaxError, Yielded, MaxDisp, Returned, ReturnDelay, MaxHomeErr, MaxStepLen, MaxStepRate,
					GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, SideSwitches, Retriggers, GDev.SetupWarnings, *DevWaitDigest()), bPass);
			}
		}
		break;
	}
	case EDevScenario::Column:
	{
		if (DevAllWaitsDone() || GDev.Elapsed > 34.0)
		{
			const TConstArrayView<FName> Groups = MakeArrayView(GDevGroups, 1);
			const FDevEval Eval = DevEvaluate(System, Groups);
			bool bArrived = false;
			double ArrivalTime = 999.0;
			if (const FDevWait* Wait = GDev.Waits.Find(GDevGroups[0]))
			{
				bArrived = Wait->bDone && Wait->Result == ERTSSquadOrderResult::Arrived;
				ArrivalTime = Wait->End >= 0.0 ? Wait->End - Wait->Start : 999.0;
			}
			double MaxDeviation = 0.0;
			for (const TPair<FName, FDevTrack>& Pair : GDev.Tracks)
			{
				if (Pair.Value.Group == GDevGroups[0])
				{
					MaxDeviation = FMath::Max(MaxDeviation, Pair.Value.MaxDeviation);
				}
			}
			const bool bPass = bArrived && Eval.Arrived == 6 && Eval.Slotted == 6 && Eval.MaxError <= 100.0 && Eval.DuplicateSlots == 0
				&& Eval.MinSlotSeparation >= 300.0 && ArrivalTime <= 20.0 && GDev.MinPairDistance >= 259.0 && GDev.SeparationViolations == 0
				&& GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
			DevFinish(World, FString::Printf(TEXT("time=%.2f maxError=%.1f slots=%d minSlotSep=%.1f maxDetour=%.1f minSep=%.1f sepViol=%d staticViol=%d results=%s"),
				ArrivalTime, Eval.MaxError, Eval.Slotted, Eval.MinSlotSeparation, MaxDeviation, GDev.MinPairDistance, GDev.SeparationViolations, GDev.StaticViolations, *DevWaitDigest()), bPass);
		}
		break;
	}
	case EDevScenario::Retreat:
	{
		if (GDev.Phase == 0 && PhaseElapsed >= 0.4)
		{
			FRTSSquadOrder RetreatOrder;
			RetreatOrder.Type = ERTSSquadOrderType::Retreat;
			RetreatOrder.Source = ERTSSquadOrderSource::Mission;
			RetreatOrder.Destination = FVector(-3000, -5800, 6);
			RetreatOrder.Formation = ERTSFormation::Compact;
			RetreatOrder.Speed = 520.0f;
			RetreatOrder.TimeoutSeconds = 20.0f;
			const FRTSSquadFeedback Fb = System.SubmitOrder(GDev.RetreatGroup, RetreatOrder);
			GDev.RetreatAcceptCode = int32(Fb.Result);
			GDev.RetreatSequence = Fb.Sequence;
			System.SetSquadSpeedScale(GDev.RetreatGroup, 3.0f);
			const TArray<FRTSSquadFeedback> Recent = System.GetRecentFeedback();
			for (const FRTSSquadFeedback& Entry : Recent)
			{
				if (Entry.Group != GDev.RetreatGroup)
				{
					continue;
				}
				if (Entry.Sequence == GDev.TrackedSequences[0] && Entry.Result == ERTSSquadOrderResult::Replaced)
				{
					++GDev.ReplacedChecks[0];
				}
				for (int32 I = 1; I < GDev.TrackedSequences.Num(); ++I)
				{
					if (Entry.Sequence == GDev.TrackedSequences[I] && Entry.Result == ERTSSquadOrderResult::Cancelled)
					{
						++GDev.RetreatQueuedCancelled;
					}
				}
			}
			const auto CheckProtected = [&](ERTSSquadOrderResult Result)
			{
				++GDev.RetreatProtectedTotal;
				GDev.RetreatProtectedMatched += Result == ERTSSquadOrderResult::Protected ? 1 : 0;
			};
			CheckProtected(DevMove(System, GDev.RetreatGroup, FVector(-1500, -5800, 6), ERTSFormation::Compact, 20.0f).Result);
			CheckProtected(DevMove(System, GDev.RetreatGroup, FVector(-1500, -5800, 6), ERTSFormation::Compact, 20.0f, true).Result);
			FRTSSquadOrder Stop;
			Stop.Type = ERTSSquadOrderType::Stop;
			CheckProtected(System.SubmitOrder(GDev.RetreatGroup, Stop).Result);
			CheckProtected(System.CancelOrder(GDev.RetreatGroup, GDev.RetreatSequence).Result);
			CheckProtected(System.CancelOrder(GDev.RetreatGroup, GDev.TrackedSequences[1]).Result);
			GDev.bRetreatActiveSeen = System.IsRetreating(GDev.RetreatGroup) && System.IsRetreating();
			GDev.Phase = 1;
			GDev.PhaseStart = GDev.Elapsed;
		}
		else if (GDev.Phase == 1)
		{
			bool bRetreatDone = false;
			for (const FRTSSquadFeedback& Entry : System.GetRecentFeedback())
			{
				if (Entry.Group == GDev.RetreatGroup && Entry.Sequence == GDev.RetreatSequence && DevIsTerminal(Entry.Result)
					&& Entry.Result != ERTSSquadOrderResult::Protected && Entry.Result != ERTSSquadOrderResult::Queued)
				{
					bRetreatDone = true;
					GDev.RetreatResult = Entry.Result;
				}
			}
			if (bRetreatDone || GDev.Elapsed - GDev.PhaseStart > 20.0)
			{
				GDev.RetreatArrivalTime = bRetreatDone ? GDev.Elapsed - GDev.PhaseStart : -1.0;
				GDev.bRetreatEndedUnlocked = !System.IsRetreating(GDev.RetreatGroup) && !System.IsRetreating();
				GDev.RetreatUnlockedCode = int32(DevMove(System, GDev.RetreatGroup, FVector(-1500, -5800, 6), ERTSFormation::Compact, 20.0f).Result);
				FRTSSquadOrder Stop;
				Stop.Type = ERTSSquadOrderType::Stop;
				Stop.Source = ERTSSquadOrderSource::Mission;
				GDev.RetreatStopCode = int32(System.SubmitOrder(GDev.RetreatGroup, Stop).Result);
				System.SetSquadSpeedScale(GDev.RetreatGroup, 1.0f);
				const bool bWaitArrived = GDev.RetreatResult == ERTSSquadOrderResult::Arrived;
				const bool bPass = GDev.AcceptedCount == 1 && GDev.QueuedCount == 3 && GDev.RetreatAcceptCode == int32(ERTSSquadOrderResult::Accepted)
					&& GDev.ReplacedChecks[0] == 1 && GDev.RetreatQueuedCancelled == 3
					&& GDev.RetreatProtectedTotal == 5 && GDev.RetreatProtectedMatched == 5 && GDev.bRetreatActiveSeen
					&& bWaitArrived && GDev.RetreatArrivalTime > 0.0 && GDev.RetreatArrivalTime <= 2.0
					&& GDev.bRetreatEndedUnlocked && GDev.RetreatUnlockedCode == int32(ERTSSquadOrderResult::Accepted)
					&& GDev.RetreatStopCode == int32(ERTSSquadOrderResult::Stopped)
					&& GDev.StaticViolations == 0 && GDev.SetupWarnings == 0;
				DevFinish(World, FString::Printf(TEXT("group=%s active=%d queued=%d retreatAccept=%d replaced=%d cancelled=%d protected=%d/%d isRetreating=%d retreatResult=%d arriveTime=%.2f unlocked=%d moveAfter=%d stopAfter=%d staticViol=%d setupWarn=%d"),
					*GDev.RetreatGroup.ToString(), GDev.AcceptedCount, GDev.QueuedCount, GDev.RetreatAcceptCode, GDev.ReplacedChecks[0], GDev.RetreatQueuedCancelled,
					GDev.RetreatProtectedMatched, GDev.RetreatProtectedTotal, GDev.bRetreatActiveSeen ? 1 : 0, int32(GDev.RetreatResult), GDev.RetreatArrivalTime,
					GDev.bRetreatEndedUnlocked ? 1 : 0, GDev.RetreatUnlockedCode, GDev.RetreatStopCode, GDev.StaticViolations, GDev.SetupWarnings), bPass);
				GDev.Phase = 2;
			}
		}
		break;
	}
	default:
		break;
	}
}
#endif

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
namespace
{
	const FName ProbeKeys[] = {TEXT("P01_02_Group_01"), TEXT("P01_02_Group_02"), TEXT("P01_02_Group_03")};

	void RunSquadProbe(const TArray<FString>& Args, UWorld* World)
	{
		if (!World || World->WorldType != EWorldType::PIE || Args.IsEmpty())
		{
			return;
		}
		URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
		if (!System)
		{
			UKismetSystemLibrary::PrintString(World, TEXT("RTS probe: subsystem missing"), false, true);
			return;
		}
		if (Args[0] == TEXT("test"))
		{
			StartSquadDevProbe(*System, Args);
			return;
		}
		if (Args[0] == TEXT("status"))
		{
			const auto Recent = System->GetRecentFeedback();
			for (FName Key : ProbeKeys)
			{
				const auto Members = System->GetMembers(Key);
				int32 Arrived = 0, Slotted = 0;
				double MaxError = 0;
				FVector Mean = FVector::ZeroVector;
				for (const FRTSSquadMemberState& Member : Members)
				{
					const FVector Location = Member.Actor->GetActorLocation();
					Mean += Location;
					Arrived += Member.bArrived;
					if (Member.Slot.IsSet())
					{
						++Slotted;
						MaxError = FMath::Max(MaxError, FVector::Dist(Location, *Member.Slot));
					}
				}
				const int32 LastIndex = Recent.FindLastByPredicate([Key](const FRTSSquadFeedback& Entry) { return Entry.Group == Key; });
				const FRTSSquadFeedback* Last = Recent.IsValidIndex(LastIndex) ? &Recent[LastIndex] : nullptr;
				UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("RTS %s members=%d slotted=%d arrived=%d maxError=%.1f mean=%s result=%d member=%s"),
					*Key.ToString(), Members.Num(), Slotted, Arrived, MaxError, *(Mean / FMath::Max(1, Members.Num())).ToCompactString(),
					Last ? int32(Last->Result) : -1, Last ? *Last->Member.ToString() : TEXT("-")), false, true);
			}
			return;
		}
		if (Args[0] == TEXT("orders"))
		{
			FRTSSquadOrder Order;
			Order.Destination = FVector(3550, 0, 4);
			Order.Priority = 2;
			const auto Active = System->SubmitOrder(ProbeKeys[0], Order);
			Order.Type = ERTSSquadOrderType::Test;
			Order.Source = ERTSSquadOrderSource::AI;
			Order.Priority = 1;
			const auto Protected = System->SubmitOrder(ProbeKeys[0], Order);
			Order.bQueue = true;
			int32 Queued = 0;
			for (int32 I = 0; I < URTSSquadMovementSubsystem::QueueCapacity; ++I)
			{
				Queued += System->SubmitOrder(ProbeKeys[0], Order).Result == EResult::Queued;
			}
			const auto Overflow = System->SubmitOrder(ProbeKeys[0], Order);
			Order.Type = ERTSSquadOrderType::Stop;
			Order.Source = ERTSSquadOrderSource::Mission;
			const auto Stop = System->SubmitOrder(ProbeKeys[0], Order);
			Order.Sequence = Active.Sequence;
			const auto Stale = System->SubmitOrder(ProbeKeys[0], Order);
			Order.Type = ERTSSquadOrderType::Test;
			Order.Sequence = 0;
			Order.bQueue = false;
			const FName Targets[] = {ProbeKeys[1], ProbeKeys[2], ProbeKeys[1]};
			const auto Sent = System->SubmitOrders(Targets, Order);
			int32 Cancelled = 0;
			for (const auto& Entry : System->GetRecentFeedback())
			{
				Cancelled += Entry.Group == ProbeKeys[0] && Entry.Source == ERTSSquadOrderSource::AI && Entry.Result == EResult::Cancelled;
			}
			const bool bPass = Active.Result == EResult::Accepted && Protected.Result == EResult::Protected && Queued == 8 && Cancelled == 8
				&& Overflow.Result == EResult::QueueFull && Stop.Result == EResult::Stopped && Stale.Result == EResult::StaleSequence
				&& Sent.Num() == 2 && Sent[0].Group == ProbeKeys[1] && Sent[1].Group == ProbeKeys[2]
				&& Sent[0].Result == EResult::TestReceived && Sent[1].Result == EResult::TestReceived;
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("RTS orders %s queued=%d cancelled=%d recipients=%d overflow=%d protected=%d stale=%d"),
				bPass ? TEXT("PASS") : TEXT("FAIL"), Queued, Cancelled, Sent.Num(), int32(Overflow.Result), int32(Protected.Result), int32(Stale.Result)), false, true);
			return;
		}
		const int32 Group = Args.Num() >= 2 ? FCString::Atoi(*Args[1]) : 0;
		if (Group < 0 || Group > UE_ARRAY_COUNT(ProbeKeys))
		{
			return;
		}
		FRTSSquadOrder Order;
		if (Args[0] == TEXT("move") && Args.Num() == 6)
		{
			Order.Destination = FVector(FCString::Atod(*Args[2]), FCString::Atod(*Args[3]), FCString::Atod(*Args[4]));
			Order.Formation = ERTSFormation(FCString::Atoi(*Args[5]));
		}
		else if (Args[0] == TEXT("stop"))
		{
			Order.Type = ERTSSquadOrderType::Stop;
		}
		else if (Args[0] == TEXT("remove") && Group > 0)
		{
			const auto Members = System->GetMembers(ProbeKeys[Group - 1]);
			if (!Members.IsEmpty())
			{
				Members.Last().Actor->Destroy();
			}
			return;
		}
		else
		{
			return;
		}
		const TConstArrayView<FName> Targets = Group == 0 ? MakeArrayView(ProbeKeys) : MakeArrayView(ProbeKeys + Group - 1, 1);
		for (const auto& Entry : System->SubmitOrders(Targets, Order))
		{
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("RTS submit %s seq=%llu result=%d"), *Entry.Group.ToString(),
				static_cast<unsigned long long>(Entry.Sequence), int32(Entry.Result)), false, true);
		}
	}

	FAutoConsoleCommandWithWorldAndArgs SquadProbe(TEXT("RTS.SquadProbe"),
		TEXT("PIE baseline: status | orders | test <gap|silo|cross|reorder|queue|formation <0..3>|invalid|column|yield|retreat> | move <group 0=all> <X> <Y> <Z> <formation 0..3> | stop <group> | remove <group>"),
		FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunSquadProbe));
}
#endif

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
namespace
{
	struct FP2ProbeState
	{
		bool bActive = false;
		TWeakObjectPtr<UWorld> World;
		TWeakObjectPtr<URTSSquadMovementSubsystem> System;
		double Elapsed = 0.0;
		double PhaseStart = 0.0;
		int32 Phase = 0;
		FName Group;
		FName HoldGroup;
		FName EnemyKey;
		uint64 AttackMoveSeq = 0;
		uint64 AttackSeq = 0;
		uint64 HoldSeq = 0;
		int32 Checks = 0;
		int32 Failed = 0;
		TArray<FVector> PauseStarts;
		TArray<FVector> HoldStarts;
		int32 LastCombatEventSeq = 0;
		FName PulseMember;
		FVector PulseStart = FVector::ZeroVector;
		TOptional<FVector> PulseSlot;
		double PulseCombatTime = 0.0;
		double PulseWaitStart = 0.0;
		float PulseElapsed = 0.0f;
		int32 PulseEventSeq = 0;
	};

	FP2ProbeState GP2;

	void P2Check(UWorld* World, const TCHAR* Name, bool bOk, const FString& Detail = FString())
	{
		++GP2.Checks;
		if (!bOk)
		{
			++GP2.Failed;
		}
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP2Probe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true);
	}

	FVector P2GroupMean(const URTSSquadMovementSubsystem& System, FName Group)
	{
		FVector Mean = FVector::ZeroVector;
		int32 Count = 0;
		for (const FRTSSquadMemberState& Member : System.GetMembers(Group))
		{
			if (const AActor* Actor = Member.Actor.Get())
			{
				Mean += Actor->GetActorLocation();
				++Count;
			}
		}
		return Count > 0 ? Mean / Count : Mean;
	}

	double P2Drift(const URTSSquadMovementSubsystem& System, FName Group, const TArray<FVector>& Starts)
	{
		double MaxDrift = 0.0;
		const TArray<FRTSSquadMemberState> Members = System.GetMembers(Group);
		for (int32 I = 0; I < Members.Num() && I < Starts.Num(); ++I)
		{
			if (const AActor* Actor = Members[I].Actor.Get())
			{
				MaxDrift = FMath::Max(MaxDrift, FVector::Dist(Actor->GetActorLocation(), Starts[I]));
			}
		}
		return MaxDrift;
	}

	void P2Capture(const URTSSquadMovementSubsystem& System, FName Group, TArray<FVector>& Out)
	{
		Out.Reset();
		for (const FRTSSquadMemberState& Member : System.GetMembers(Group))
		{
			if (const AActor* Actor = Member.Actor.Get())
			{
				Out.Add(Actor->GetActorLocation());
			}
		}
	}

	bool P2FindDestination(UWorld* World, const FVector& Center, FVector& OutDestination)
	{
		for (int32 Ring = 1; Ring <= 6; ++Ring)
		{
			for (int32 Step = 0; Step < 8; ++Step)
			{
				const double Angle = Step * UE_PI / 4.0;
				const FVector XY = Center + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (450.0 * Ring);
				FVector Ground = FVector::ZeroVector;
				if (FRTSFormationPlanner::ProjectGround(*World, FVector(XY.X, XY.Y, Center.Z), 150.0, Ground)
					&& FRTSFormationPlanner::IsClear(*World, Ground) && FMath::Abs(Ground.Z - Center.Z) <= 60.0)
				{
					OutDestination = Ground;
					return true;
				}
			}
		}
		return false;
	}

}

static void P2BeginScenario(URTSSquadMovementSubsystem& System)
{
	UWorld* World = System.GetWorld();
	if (!World)
	{
		return;
	}
	// Clear any pre-existing order without depending on the queue refill path under test.
	FRTSSquadOrder Clear;
	Clear.Type = ERTSSquadOrderType::Stop;
	System.SubmitOrder(GP2.Group, Clear);
	if (GP2.HoldGroup != GP2.Group)
	{
		System.SubmitOrder(GP2.HoldGroup, Clear);
	}
	const TArray<FRTSSquadMemberState> Members = System.GetMembers(GP2.Group);
	const FName OwnKey = Members.Num() > 0 ? Members[0].Key : NAME_None;
	FRTSSquadOrder Bad;
	Bad.Type = ERTSSquadOrderType::Attack;
	Bad.TargetUnitKey = NAME_None;
	const FRTSSquadFeedback BadNone = System.SubmitOrder(GP2.Group, Bad);
	Bad.TargetUnitKey = OwnKey;
	const FRTSSquadFeedback BadOwn = System.SubmitOrder(GP2.Group, Bad);
	Bad.TargetUnitKey = FName(TEXT("NoSuchCombatUnit"));
	const FRTSSquadFeedback BadMissing = System.SubmitOrder(GP2.Group, Bad);
	P2Check(World, TEXT("attack_target_safety"), BadNone.Result == ERTSSquadOrderResult::InvalidTarget
		&& BadOwn.Result == ERTSSquadOrderResult::InvalidTarget && BadMissing.Result == ERTSSquadOrderResult::InvalidTarget,
		FString::Printf(TEXT("none=%d own=%d missing=%d"), int32(BadNone.Result), int32(BadOwn.Result), int32(BadMissing.Result)));
	const FVector Mean = P2GroupMean(System, GP2.Group);
	FVector Destination = Mean;
	const bool bFoundDest = P2FindDestination(World, Mean, Destination);
	FRTSSquadOrder AttackMove;
	AttackMove.Type = ERTSSquadOrderType::AttackMove;
	AttackMove.Source = ERTSSquadOrderSource::Player;
	AttackMove.Destination = Destination;
	AttackMove.Formation = ERTSFormation::Compact;
	AttackMove.Speed = 520.0f;
	AttackMove.TimeoutSeconds = 12.0f;
	const FRTSSquadFeedback AmFb = System.SubmitOrder(GP2.Group, AttackMove);
	GP2.AttackMoveSeq = AmFb.Sequence;
	P2Check(World, TEXT("attackmove_accept"), bFoundDest && AmFb.Result == ERTSSquadOrderResult::Accepted,
		FString::Printf(TEXT("foundDest=%d result=%d dest=(%.0f,%.0f,%.0f)"), bFoundDest ? 1 : 0, int32(AmFb.Result), Destination.X, Destination.Y, Destination.Z));
	FRTSSquadOrder Stale = AttackMove;
	Stale.Sequence = GP2.AttackMoveSeq;
	const FRTSSquadFeedback StaleFb = System.SubmitOrder(GP2.Group, Stale);
	P2Check(World, TEXT("stale_sequence"), StaleFb.Result == ERTSSquadOrderResult::StaleSequence, FString::Printf(TEXT("result=%d"), int32(StaleFb.Result)));
	FRTSSquadOrder Attack;
	Attack.Type = ERTSSquadOrderType::Attack;
	Attack.Source = ERTSSquadOrderSource::Player;
	Attack.TargetUnitKey = GP2.EnemyKey;
	Attack.Formation = ERTSFormation::Compact;
	Attack.Speed = 520.0f;
	Attack.TimeoutSeconds = 12.0f;
	Attack.bQueue = true;
	const FRTSSquadFeedback AtFb = System.SubmitOrder(GP2.Group, Attack);
	GP2.AttackSeq = AtFb.Sequence;
	FRTSSquadOrder Hold;
	Hold.Type = ERTSSquadOrderType::HoldPosition;
	Hold.Source = ERTSSquadOrderSource::Player;
	Hold.bQueue = true;
	const FRTSSquadFeedback HdFb = System.SubmitOrder(GP2.Group, Hold);
	GP2.HoldSeq = HdFb.Sequence;
	P2Check(World, TEXT("queue_new_orders"), AtFb.Result == ERTSSquadOrderResult::Queued && HdFb.Result == ERTSSquadOrderResult::Queued
		&& HdFb.Sequence > AtFb.Sequence,
		FString::Printf(TEXT("attack=%d/%llu hold=%d/%llu"), int32(AtFb.Result), static_cast<unsigned long long>(AtFb.Sequence),
			int32(HdFb.Result), static_cast<unsigned long long>(HdFb.Sequence)));
	TArray<uint64> ExtraSeqs;
	int32 ExtraQueued = 0;
	FRTSSquadOrder Extra = AttackMove;
	Extra.bQueue = true;
	Extra.Sequence = 0;
	for (int32 I = 0; I < URTSSquadMovementSubsystem::QueueCapacity - 2; ++I)
	{
		const FRTSSquadFeedback Fb = System.SubmitOrder(GP2.Group, Extra);
		ExtraQueued += Fb.Result == ERTSSquadOrderResult::Queued ? 1 : 0;
		ExtraSeqs.Add(Fb.Sequence);
	}
	const FRTSSquadFeedback Overflow = System.SubmitOrder(GP2.Group, Extra);
	const FRTSSquadQueueSnapshot Full = System.GetQueueSnapshot(GP2.Group);
	const bool bOrdered = Full.Ordered.Num() == 9 && Full.Pending.Num() == 8
		&& Full.Active.Type == ERTSSquadOrderType::AttackMove
		&& Full.Pending[0].Type == ERTSSquadOrderType::Attack && Full.Pending[0].TargetUnitKey == GP2.EnemyKey
		&& Full.Pending[1].Type == ERTSSquadOrderType::HoldPosition
		&& Full.Pending[0].Sequence < Full.Pending[1].Sequence;
	P2Check(World, TEXT("queue_capacity_order"), ExtraQueued == 6 && Overflow.Result == ERTSSquadOrderResult::QueueFull && bOrdered,
		FString::Printf(TEXT("queued=%d overflow=%d pending=%d ordered=%d"), ExtraQueued, int32(Overflow.Result), Full.Pending.Num(), Full.Ordered.Num()));
	int32 ExtrasCancelled = 0;
	for (uint64 Seq : ExtraSeqs)
	{
		ExtrasCancelled += System.CancelOrder(GP2.Group, Seq).Result == ERTSSquadOrderResult::Cancelled ? 1 : 0;
	}
	const FRTSSquadQueueSnapshot Chain = System.GetQueueSnapshot(GP2.Group);
	P2Check(World, TEXT("queue_snapshot"), ExtrasCancelled == 6 && Chain.bValid && Chain.bHasActive && Chain.Pending.Num() == 2
		&& Chain.Pending[0].Type == ERTSSquadOrderType::Attack && Chain.Pending[0].TargetUnitKey == GP2.EnemyKey
		&& Chain.Pending[1].Type == ERTSSquadOrderType::HoldPosition && Chain.Ordered.Num() == 3
		&& Chain.Ordered[0].Sequence == GP2.AttackMoveSeq && Chain.Ordered[1].Sequence == GP2.AttackSeq && Chain.Ordered[2].Sequence == GP2.HoldSeq,
		FString::Printf(TEXT("cancelled=%d pending=%d ordered=%d"), ExtrasCancelled, Chain.Pending.Num(), Chain.Ordered.Num()));
	P2Capture(System, GP2.Group, GP2.PauseStarts);
	GP2.bActive = true;
	GP2.Phase = 1;
	GP2.PhaseStart = GP2.Elapsed;
}

static void TickP2Probe(URTSSquadMovementSubsystem& System, float DeltaTime)
{
	if (!GP2.bActive || GP2.System.Get() != &System)
		{
			return;
		}
		UWorld* World = System.GetWorld();
		URTSCombatSimulation* Combat = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (!World || !Combat)
		{
			return;
		}
		GP2.Elapsed += DeltaTime;
		const double PhaseElapsed = GP2.Elapsed - GP2.PhaseStart;
		if (GP2.Phase == 0)
		{
			const FRTSCombatSnapshot BufferSnap = Combat->GetSnapshot();
			if (!BufferSnap.bBufferActive || BufferSnap.BufferRemaining <= 0.15f)
			{
				P2BeginScenario(System);
			}
		}
		else if (GP2.Phase == 1)
		{
			const FRTSSquadQueueSnapshot Snap = System.GetQueueSnapshot(GP2.Group);
			const bool bEngaged = Combat->IsSquadEngaged(GP2.Group);
			const bool bActiveAttackMove = Snap.bHasActive && Snap.Active.Type == ERTSSquadOrderType::AttackMove
				&& Snap.Active.Sequence == GP2.AttackMoveSeq;
			if (GP2.PulseMember.IsNone())
			{
				for (const FRTSCombatEvent& Event : Combat->GetRecentEvents())
				{
					if (Event.Sequence <= GP2.LastCombatEventSeq)
					{
						continue;
					}
					GP2.LastCombatEventSeq = Event.Sequence;
					if (Event.Type != ERTSCombatEventType::FirePulse || !bActiveAttackMove || !bEngaged)
					{
						continue;
					}
					for (const FRTSSquadMemberState& Member : System.GetMembers(GP2.Group))
					{
						if (Member.Key != Event.SourceKey)
						{
							continue;
						}
						const AActor* Actor = Member.Actor.Get();
						if (Actor)
						{
							GP2.PulseMember = Event.SourceKey;
							GP2.PulseStart = Actor->GetActorLocation();
							GP2.PulseSlot = Member.Slot;
							GP2.PulseCombatTime = Event.TimeSeconds;
							GP2.PulseEventSeq = Event.Sequence;
							GP2.PulseElapsed = Snap.ActiveElapsedSeconds;
							GP2.PulseWaitStart = GP2.Elapsed;
						}
						break;
					}
					if (!GP2.PulseMember.IsNone())
					{
						break;
					}
				}
				if (GP2.PulseMember.IsNone() && PhaseElapsed >= 3.0)
				{
					P2Check(World, TEXT("attackmove_engaged_advance"), false,
						FString::Printf(TEXT("member=none pulse=none engaged=%d pause=%d pending=%d elapsed=%.3f"),
							bEngaged ? 1 : 0, Snap.bTemporaryPause ? 1 : 0, Snap.Pending.Num(), Snap.ActiveElapsedSeconds));
					P2Check(World, TEXT("attackmove_engaged_queue_timer"), false,
						FString::Printf(TEXT("member=none timeout=3.000 pending=%d ordered=%d active=%d"), Snap.Pending.Num(), Snap.Ordered.Num(), Snap.bHasActive ? 1 : 0));
					const FRTSSquadFeedback Cancel = System.CancelOrder(GP2.Group, GP2.AttackMoveSeq);
					P2Check(World, TEXT("attackmove_cancel"), Cancel.Result == ERTSSquadOrderResult::Cancelled, FString::Printf(TEXT("result=%d"), int32(Cancel.Result)));
					GP2.Phase = 2;
					GP2.PhaseStart = GP2.Elapsed;
				}
			}
			else if (GP2.Elapsed - GP2.PulseWaitStart >= 0.32)
			{
				const FRTSSquadQueueSnapshot After = System.GetQueueSnapshot(GP2.Group);
				const bool bEngagedAfter = Combat->IsSquadEngaged(GP2.Group);
				FVector End = GP2.PulseStart;
				bool bFoundActor = false;
				for (const FRTSSquadMemberState& Member : System.GetMembers(GP2.Group))
				{
					if (Member.Key == GP2.PulseMember && Member.Actor.IsValid())
					{
						End = Member.Actor->GetActorLocation();
						bFoundActor = true;
						break;
					}
				}
				const FVector Delta = (End - GP2.PulseStart) * FVector(1.0, 1.0, 0.0);
				const double Dist = Delta.Size();
				double Forward = 0.0;
				if (GP2.PulseSlot.IsSet())
				{
					const FVector ToSlot = (*GP2.PulseSlot - GP2.PulseStart) * FVector(1.0, 1.0, 0.0);
					if (!ToSlot.IsNearlyZero())
					{
						Forward = FVector::DotProduct(Delta, ToSlot.GetSafeNormal());
					}
				}
				const bool bSameActive = After.bHasActive && After.Active.Type == ERTSSquadOrderType::AttackMove
					&& After.Active.Sequence == GP2.AttackMoveSeq;
				const bool bQueueKept = After.Pending.Num() == 2 && After.Ordered.Num() == 3
					&& After.Pending[0].Type == ERTSSquadOrderType::Attack && After.Pending[0].Sequence == GP2.AttackSeq
					&& After.Pending[0].TargetUnitKey == GP2.EnemyKey
					&& After.Pending[1].Type == ERTSSquadOrderType::HoldPosition && After.Pending[1].Sequence == GP2.HoldSeq;
				const double ElapsedDelta = static_cast<double>(After.ActiveElapsedSeconds) - static_cast<double>(GP2.PulseElapsed);
				const bool bAdvance = bFoundActor && bEngagedAfter && bSameActive && !After.bTemporaryPause && Dist >= 20.0 && Forward > 5.0;
				P2Check(World, TEXT("attackmove_engaged_advance"), bAdvance,
					FString::Printf(TEXT("member=%s pulseT=%.2f seq=%d dist=%.1f fwd=%.1f engaged=%d pause=%d"),
						*GP2.PulseMember.ToString(), GP2.PulseCombatTime, GP2.PulseEventSeq, Dist, Forward,
						bEngagedAfter ? 1 : 0, After.bTemporaryPause ? 1 : 0));
				const bool bQueueTimer = bSameActive && ElapsedDelta >= 0.15 && bQueueKept;
				P2Check(World, TEXT("attackmove_engaged_queue_timer"), bQueueTimer,
					FString::Printf(TEXT("elapsed=%.3f dElapsed=%.3f pending=%d ordered=%d attack=%d hold=%d"),
						After.ActiveElapsedSeconds, ElapsedDelta, After.Pending.Num(), After.Ordered.Num(),
						After.Pending.Num() > 0 && After.Pending[0].Type == ERTSSquadOrderType::Attack ? 1 : 0,
						After.Pending.Num() > 1 && After.Pending[1].Type == ERTSSquadOrderType::HoldPosition ? 1 : 0));
				const FRTSSquadFeedback Cancel = System.CancelOrder(GP2.Group, GP2.AttackMoveSeq);
				P2Check(World, TEXT("attackmove_cancel"), Cancel.Result == ERTSSquadOrderResult::Cancelled, FString::Printf(TEXT("result=%d"), int32(Cancel.Result)));
				GP2.Phase = 2;
				GP2.PhaseStart = GP2.Elapsed;
			}
		}
		else if (GP2.Phase == 2 && PhaseElapsed >= 0.35)
		{
			const FRTSCombatSnapshot CombatSnap = Combat->GetSnapshot();
			bool bPriority = false;
			for (const FRTSCombatUnitSnapshot& Unit : CombatSnap.Units)
			{
				if (Unit.GroupKey == GP2.Group && Unit.bHasTarget && Unit.TargetKey == GP2.EnemyKey)
				{
					bPriority = true;
					break;
				}
			}
			if (bPriority || PhaseElapsed >= 1.5)
			{
				const FRTSSquadQueueSnapshot Snap = System.GetQueueSnapshot(GP2.Group);
				const bool bActiveAttack = Snap.bHasActive && Snap.Active.Type == ERTSSquadOrderType::Attack
					&& Snap.Active.Sequence == GP2.AttackSeq && Snap.Active.TargetUnitKey == GP2.EnemyKey;
				const bool bPendingHold = Snap.Pending.Num() == 1 && Snap.Pending[0].Type == ERTSSquadOrderType::HoldPosition
					&& Snap.Ordered.Num() == 2 && Snap.Ordered[0].Sequence == GP2.AttackSeq;
				P2Check(World, TEXT("attack_active_chain"), bActiveAttack && bPendingHold,
					FString::Printf(TEXT("activeType=%d activeSeq=%llu target=%s pending=%d ordered=%d"),
						Snap.bHasActive ? int32(Snap.Active.Type) : -1, static_cast<unsigned long long>(Snap.Active.Sequence),
						*Snap.Active.TargetUnitKey.ToString(), Snap.Pending.Num(), Snap.Ordered.Num()));
				P2Check(World, TEXT("attack_target_priority"), bPriority,
					FString::Printf(TEXT("enemy=%s matched=%d"), *GP2.EnemyKey.ToString(), bPriority ? 1 : 0));
				const FRTSSquadFeedback Cancel = System.CancelOrder(GP2.Group, GP2.AttackSeq);
				P2Check(World, TEXT("attack_cancel"), Cancel.Result == ERTSSquadOrderResult::Cancelled, FString::Printf(TEXT("result=%d"), int32(Cancel.Result)));
				GP2.Phase = 3;
				GP2.PhaseStart = GP2.Elapsed;
			}
		}
		else if (GP2.Phase == 3 && PhaseElapsed >= 0.35)
		{
			const FRTSSquadQueueSnapshot Snap = System.GetQueueSnapshot(GP2.Group);
			const bool bHold = Snap.bHasActive && Snap.Active.Type == ERTSSquadOrderType::HoldPosition
				&& Snap.Active.Sequence == GP2.HoldSeq && Snap.bHolding && !Snap.bTemporaryPause
				&& Snap.Pending.IsEmpty() && Snap.Ordered.Num() == 1;
			P2Check(World, TEXT("hold_active"), bHold,
				FString::Printf(TEXT("activeType=%d holding=%d pending=%d ordered=%d"), Snap.bHasActive ? int32(Snap.Active.Type) : -1,
					Snap.bHolding ? 1 : 0, Snap.Pending.Num(), Snap.Ordered.Num()));
			P2Capture(System, GP2.Group, GP2.HoldStarts);
			GP2.Phase = 4;
			GP2.PhaseStart = GP2.Elapsed;
		}
		else if (GP2.Phase == 4 && PhaseElapsed >= 0.5)
		{
			const FRTSSquadQueueSnapshot Snap = System.GetQueueSnapshot(GP2.Group);
			const double Drift = P2Drift(System, GP2.Group, GP2.HoldStarts);
			const bool bHoldStill = Snap.bHasActive && Snap.Active.Type == ERTSSquadOrderType::HoldPosition
				&& Snap.Active.Sequence == GP2.HoldSeq && Snap.bHolding && !Snap.bTemporaryPause && Drift <= 2.0;
			P2Check(World, TEXT("hold_still"), bHoldStill, FString::Printf(TEXT("drift=%.2f holding=%d"), Drift, Snap.bHolding ? 1 : 0));
			const FRTSSquadFeedback Cancel = System.CancelOrder(GP2.Group, GP2.HoldSeq);
			const FRTSSquadQueueSnapshot After = System.GetQueueSnapshot(GP2.Group);
			P2Check(World, TEXT("hold_release_cancel"), Cancel.Result == ERTSSquadOrderResult::Cancelled && !After.bHasActive,
				FString::Printf(TEXT("result=%d active=%d"), int32(Cancel.Result), After.bHasActive ? 1 : 0));
			const FName HoldGroup = GP2.HoldGroup;
			FRTSSquadOrder HoldOrder;
			HoldOrder.Type = ERTSSquadOrderType::HoldPosition;
			HoldOrder.Source = ERTSSquadOrderSource::Player;
			const FRTSSquadFeedback H1 = System.SubmitOrder(HoldGroup, HoldOrder);
			const FRTSSquadFeedback C1 = System.CancelOrder(HoldGroup, H1.Sequence);
			P2Check(World, TEXT("hold_release_x"), H1.Result == ERTSSquadOrderResult::Accepted && C1.Result == ERTSSquadOrderResult::Cancelled
				&& !System.GetQueueSnapshot(HoldGroup).bHasActive,
				FString::Printf(TEXT("accept=%d cancel=%d"), int32(H1.Result), int32(C1.Result)));
			const FRTSSquadFeedback H2 = System.SubmitOrder(HoldGroup, HoldOrder);
			FVector HoldDest = P2GroupMean(System, HoldGroup);
			const bool bHoldDest = P2FindDestination(World, HoldDest, HoldDest);
			FRTSSquadOrder NewOrder;
			NewOrder.Type = ERTSSquadOrderType::AttackMove;
			NewOrder.Source = ERTSSquadOrderSource::Player;
			NewOrder.Destination = HoldDest;
			NewOrder.Formation = ERTSFormation::Compact;
			NewOrder.Speed = 520.0f;
			NewOrder.TimeoutSeconds = 12.0f;
			const FRTSSquadFeedback NewFb = System.SubmitOrder(HoldGroup, NewOrder);
			bool bReplaced = false;
			for (const FRTSSquadFeedback& Entry : System.GetRecentFeedback())
			{
				if (Entry.Group == HoldGroup && Entry.Sequence == H2.Sequence && Entry.Result == ERTSSquadOrderResult::Replaced)
				{
					bReplaced = true;
				}
			}
			const FRTSSquadQueueSnapshot NewActive = System.GetQueueSnapshot(HoldGroup);
			const FRTSSquadFeedback NewCancel = System.CancelOrder(HoldGroup, NewFb.Sequence);
			P2Check(World, TEXT("hold_release_new_command"), H2.Result == ERTSSquadOrderResult::Accepted && bHoldDest
				&& NewFb.Result == ERTSSquadOrderResult::Accepted && bReplaced
				&& NewActive.bHasActive && NewActive.Active.Type == ERTSSquadOrderType::AttackMove
				&& NewCancel.Result == ERTSSquadOrderResult::Cancelled && !System.GetQueueSnapshot(HoldGroup).bHasActive,
				FString::Printf(TEXT("accept=%d new=%d replaced=%d cancel=%d"), int32(H2.Result), int32(NewFb.Result), bReplaced ? 1 : 0, int32(NewCancel.Result)));
			P2Check(World, TEXT("summary"), GP2.Failed == 0, FString::Printf(TEXT("group=%s enemy=%s checks=%d failed=%d"),
				*GP2.Group.ToString(), *GP2.EnemyKey.ToString(), GP2.Checks, GP2.Failed));
			GP2.Phase = 5;
			GP2.bActive = false;
		}
	}

	void StartP2Probe(URTSSquadMovementSubsystem& System)
	{
		UWorld* World = System.GetWorld();
		URTSCombatSimulation* Combat = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (!World || !Combat || !Combat->IsScenarioStarted())
		{
			if (World)
			{
				UKismetSystemLibrary::PrintString(World, TEXT("[RTSP2Probe] FAIL combat scenario not started"), true, true);
			}
			return;
		}
		GP2 = FP2ProbeState{};
		GP2.World = World;
		GP2.System = &System;
		for (const FRTSCombatEvent& Event : Combat->GetRecentEvents())
		{
			GP2.LastCombatEventSeq = FMath::Max(GP2.LastCombatEventSeq, Event.Sequence);
		}
		const FRTSCombatSnapshot Snapshot = Combat->GetSnapshot();
		for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
		{
			if (Squad.Faction == ERTSCombatFaction::Friendly && Squad.AliveCount > 0 && !System.GetMembers(Squad.GroupKey).IsEmpty())
			{
				if (GP2.Group.IsNone())
				{
					GP2.Group = Squad.GroupKey;
				}
				if (Combat->IsSquadEngaged(Squad.GroupKey))
				{
					GP2.Group = Squad.GroupKey;
					break;
				}
			}
		}
		for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
		{
			if (Squad.Faction == ERTSCombatFaction::Friendly && Squad.AliveCount > 0 && Squad.GroupKey != GP2.Group && !System.GetMembers(Squad.GroupKey).IsEmpty())
			{
				GP2.HoldGroup = Squad.GroupKey;
				break;
			}
		}
		if (GP2.HoldGroup.IsNone())
		{
			GP2.HoldGroup = GP2.Group;
		}
		for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
		{
			if (Unit.bAlive && Unit.GroupKey == GP2.Group && Unit.bHasTarget && !Unit.TargetKey.IsNone())
			{
				GP2.EnemyKey = Unit.TargetKey;
				break;
			}
		}
		if (GP2.EnemyKey.IsNone())
		{
			for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
			{
				if (Unit.bAlive && Unit.Faction == ERTSCombatFaction::Enemy)
				{
					GP2.EnemyKey = Unit.UnitKey;
					break;
				}
			}
		}
		if (GP2.Group.IsNone() || GP2.EnemyKey.IsNone())
		{
			UKismetSystemLibrary::PrintString(World, TEXT("[RTSP2Probe] FAIL no friendly squad or enemy unit"), true, true);
			return;
		}
		// Defer order setup until the simulation's own entry buffer is about to end.
		GP2.Phase = 0;
		GP2.PhaseStart = GP2.Elapsed;
		GP2.bActive = true;
	}

	void RunP2Probe(const TArray<FString>& Args, UWorld* World)
	{
		if (!World || World->WorldType != EWorldType::PIE)
		{
			return;
		}
		if (URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>())
		{
			StartP2Probe(*System);
		}
	}

static void ResetP2Probe()
{
	GP2 = FP2ProbeState{};
}

static FAutoConsoleCommandWithWorldAndArgs P2ProbeCommand(TEXT("RTS.P2Probe"),
	TEXT("PIE validation: AttackMove pause, Attack target priority, HoldPosition and ordered queue snapshot"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunP2Probe));
#endif

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
namespace
{
	struct FP3ProbeState
	{
		bool bActive = false;
		TWeakObjectPtr<UWorld> World;
		TWeakObjectPtr<URTSSquadMovementSubsystem> System;
		double Elapsed = 0.0;
		FName Group;
		uint64 MoveSeq = 0;
		TArray<TWeakObjectPtr<AActor>> Members;
		TArray<FVector> Starts;
		int32 Checks = 0;
		int32 Failed = 0;
	};

	FP3ProbeState GP3;

	void P3Check(UWorld* World, const TCHAR* Name, bool bOk, const FString& Detail)
	{
		++GP3.Checks;
		if (!bOk)
		{
			++GP3.Failed;
		}
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSP3Probe] %s %s %s"),
			bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true);
	}

	bool P3SameActiveMove(const FRTSSquadQueueSnapshot& Before, const FRTSSquadQueueSnapshot& After, uint64 Sequence)
	{
		return Before.bHasActive && After.bHasActive
			&& Before.Active.Sequence == Sequence && After.Active.Sequence == Sequence
			&& Before.Active.Type == ERTSSquadOrderType::Move && After.Active.Type == ERTSSquadOrderType::Move
			&& Before.Active.Source == ERTSSquadOrderSource::AI && After.Active.Source == ERTSSquadOrderSource::AI
			&& Before.Active.Destination.Equals(After.Active.Destination, 1.0)
			&& Before.Pending.Num() == After.Pending.Num() && Before.Ordered.Num() == After.Ordered.Num();
	}

	bool P3FindDestination(UWorld* World, const FVector& Center, FVector& OutDestination)
	{
		for (int32 Ring = 2; Ring <= 5; ++Ring)
		{
			for (int32 Step = 0; Step < 8; ++Step)
			{
				const double Angle = Step * UE_PI / 4.0;
				const FVector XY = Center + FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0) * (450.0 * Ring);
				FVector Ground = FVector::ZeroVector;
				if (!FRTSFormationPlanner::ProjectGround(*World, FVector(XY.X, XY.Y, Center.Z), 200.0, Ground)
					|| !FRTSFormationPlanner::IsClear(*World, Ground) || FMath::Abs(Ground.Z - Center.Z) > 60.0
					|| FMath::Abs(Ground.X) > 8500.0 || FMath::Abs(Ground.Y) > 7000.0)
				{
					continue;
				}
				const FVector Facing = (Ground - Center).GetSafeNormal2D();
				if (Facing.IsNearlyZero())
				{
					continue;
				}
				const TArray<FVector> Slots = FRTSFormationPlanner::MakeSlots(ERTSFormation::Compact, 6, Ground, Facing);
				bool bFits = Slots.Num() == 6;
				for (FVector Slot : Slots)
				{
					if (!FRTSFormationPlanner::ProjectGround(*World, Slot, 45.0, Slot)
						|| !FRTSFormationPlanner::IsClear(*World, Slot) || FMath::Abs(Slot.Z - Ground.Z) > FRTSFormationPlanner::MaxStep)
					{
						bFits = false;
						break;
					}
				}
				if (bFits)
				{
					OutDestination = Ground;
					return true;
				}
			}
		}
		return false;
	}

	void StartP3Probe(URTSSquadMovementSubsystem& System, UWorld* World)
	{
		GP3 = FP3ProbeState{};
		GP3.World = World;
		GP3.System = &System;
		GP3.Group = FName(TEXT("P02_Combat_G2"));
		URTSCombatSimulation* Combat = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		P3Check(World, TEXT("scenario_started"), Combat && Combat->IsScenarioStarted() && Combat->GetOutcome() == ERTSCombatOutcome::Ongoing,
			FString::Printf(TEXT("combat=%d started=%d outcome=%d"), Combat ? 1 : 0, Combat && Combat->IsScenarioStarted() ? 1 : 0,
				Combat ? int32(Combat->GetOutcome()) : -1));
		if (!Combat || !Combat->IsScenarioStarted() || Combat->GetOutcome() != ERTSCombatOutcome::Ongoing)
		{
			GP3.bActive = false;
			return;
		}
		const TArray<FRTSSquadMemberState> Members = System.GetMembers(GP3.Group);
		int32 EnemyCombat = 0, AliveCombat = 0, Ineligible = 0;
		FVector Centroid = FVector::ZeroVector;
		for (const FRTSSquadMemberState& Member : Members)
		{
			AActor* Actor = Member.Actor.Get();
			if (!Actor)
			{
				continue;
			}
			if (const ARTSSelectionMember* CombatMember = Cast<ARTSSelectionMember>(Actor))
			{
				EnemyCombat += CombatMember->IsCombatMember() && CombatMember->GetCombatFaction() == ERTSCombatFaction::Enemy ? 1 : 0;
				AliveCombat += CombatMember->IsCombatAlive() ? 1 : 0;
				Ineligible += !CombatMember->IsSelectionEligible() ? 1 : 0;
			}
			GP3.Members.Add(Member.Actor);
			GP3.Starts.Add(Actor->GetActorLocation());
			Centroid += Actor->GetActorLocation();
		}
		P3Check(World, TEXT("enemy_registered"), Members.Num() == 6 && EnemyCombat == 6 && AliveCombat == 6 && GP3.Members.Num() == 6,
			FString::Printf(TEXT("members=%d enemyCombat=%d alive=%d"), Members.Num(), EnemyCombat, AliveCombat));
		P3Check(World, TEXT("player_selection_unchanged"), Members.Num() == 6 && Ineligible == 6,
			FString::Printf(TEXT("ineligible=%d/6"), Ineligible));
		if (Members.Num() != 6 || GP3.Members.Num() != 6)
		{
			P3Check(World, TEXT("summary"), false, FString::Printf(TEXT("checks=%d failed=%d"), GP3.Checks, GP3.Failed));
			GP3.bActive = false;
			return;
		}
		Centroid /= 6.0;
		FVector Destination = FVector::ZeroVector;
		const bool bFoundDestination = P3FindDestination(World, Centroid, Destination);
		FRTSSquadOrder Move;
		Move.Type = ERTSSquadOrderType::Move;
		Move.Source = ERTSSquadOrderSource::AI;
		Move.Destination = Destination;
		Move.Formation = ERTSFormation::Compact;
		Move.Speed = 520.0f;
		Move.TimeoutSeconds = 18.0f;
		Move.bInterruptible = true;
		Move.bQueue = false;
		const FRTSSquadFeedback MoveFb = bFoundDestination ? System.SubmitOrder(GP3.Group, Move) : FRTSSquadFeedback{GP3.Group, 0, ERTSSquadOrderSource::AI, ERTSSquadOrderResult::InvalidTarget, Destination, NAME_None};
		GP3.MoveSeq = MoveFb.Sequence;
		P3Check(World, TEXT("ai_move_accept"), bFoundDestination && MoveFb.Result == ERTSSquadOrderResult::Accepted,
			FString::Printf(TEXT("foundDest=%d result=%d seq=%llu dest=(%.0f,%.0f,%.0f)"), bFoundDestination ? 1 : 0, int32(MoveFb.Result),
				static_cast<unsigned long long>(MoveFb.Sequence), Destination.X, Destination.Y, Destination.Z));
		if (MoveFb.Result != ERTSSquadOrderResult::Accepted)
		{
			P3Check(World, TEXT("summary"), false, FString::Printf(TEXT("checks=%d failed=%d"), GP3.Checks, GP3.Failed));
			GP3.bActive = false;
			return;
		}
		const FRTSSquadQueueSnapshot AcceptedSnap = System.GetQueueSnapshot(GP3.Group);
		P3Check(World, TEXT("ai_move_active"), P3SameActiveMove(AcceptedSnap, AcceptedSnap, GP3.MoveSeq),
			FString::Printf(TEXT("active=%d seq=%llu source=%d"), AcceptedSnap.bHasActive ? 1 : 0,
				static_cast<unsigned long long>(AcceptedSnap.Active.Sequence), int32(AcceptedSnap.Active.Source)));
		const auto TryReject = [&](const TCHAR* Name, const FRTSSquadOrder& Order)
		{
			const FRTSSquadQueueSnapshot Before = System.GetQueueSnapshot(GP3.Group);
			const FRTSSquadFeedback Fb = System.SubmitOrder(GP3.Group, Order);
			const FRTSSquadQueueSnapshot After = System.GetQueueSnapshot(GP3.Group);
			const bool bSame = P3SameActiveMove(Before, After, GP3.MoveSeq);
			P3Check(World, Name, Fb.Result == ERTSSquadOrderResult::Protected && bSame,
				FString::Printf(TEXT("result=%d queuePreserved=%d activeSeq=%llu pending=%d->%d"), int32(Fb.Result), bSame ? 1 : 0,
					After.bHasActive ? static_cast<unsigned long long>(After.Active.Sequence) : 0ull, Before.Pending.Num(), After.Pending.Num()));
		};
		FRTSSquadOrder PlayerMove;
		PlayerMove.Type = ERTSSquadOrderType::Move;
		PlayerMove.Source = ERTSSquadOrderSource::Player;
		PlayerMove.Destination = Destination;
		PlayerMove.Formation = ERTSFormation::Compact;
		PlayerMove.Speed = 520.0f;
		PlayerMove.TimeoutSeconds = 18.0f;
		PlayerMove.bInterruptible = true;
		PlayerMove.bQueue = false;
		TryReject(TEXT("player_move_rejected"), PlayerMove);
		FRTSSquadOrder PlayerStop;
		PlayerStop.Type = ERTSSquadOrderType::Stop;
		PlayerStop.Source = ERTSSquadOrderSource::Player;
		TryReject(TEXT("player_stop_rejected"), PlayerStop);
		FRTSSquadOrder PlayerRetreat;
		PlayerRetreat.Type = ERTSSquadOrderType::Retreat;
		PlayerRetreat.Source = ERTSSquadOrderSource::Player;
		PlayerRetreat.Destination = Destination;
		PlayerRetreat.Formation = ERTSFormation::Compact;
		PlayerRetreat.Speed = 520.0f;
		PlayerRetreat.TimeoutSeconds = 20.0f;
		PlayerRetreat.bInterruptible = false;
		TryReject(TEXT("player_retreat_rejected"), PlayerRetreat);
		FRTSSquadOrder PlayerHold;
		PlayerHold.Type = ERTSSquadOrderType::HoldPosition;
		PlayerHold.Source = ERTSSquadOrderSource::Player;
		TryReject(TEXT("player_hold_rejected"), PlayerHold);
		FRTSSquadOrder PlayerAttackMove;
		PlayerAttackMove.Type = ERTSSquadOrderType::AttackMove;
		PlayerAttackMove.Source = ERTSSquadOrderSource::Player;
		PlayerAttackMove.Destination = Destination;
		PlayerAttackMove.Formation = ERTSFormation::Compact;
		PlayerAttackMove.Speed = 520.0f;
		PlayerAttackMove.TimeoutSeconds = 18.0f;
		TryReject(TEXT("player_attackmove_rejected"), PlayerAttackMove);
		const FRTSSquadQueueSnapshot BeforeCancel = System.GetQueueSnapshot(GP3.Group);
		const FRTSSquadFeedback CancelFb = System.CancelOrder(GP3.Group, GP3.MoveSeq);
		const FRTSSquadQueueSnapshot AfterCancel = System.GetQueueSnapshot(GP3.Group);
		const bool bCancelPreserved = P3SameActiveMove(BeforeCancel, AfterCancel, GP3.MoveSeq);
		P3Check(World, TEXT("player_cancel_rejected"), CancelFb.Result == ERTSSquadOrderResult::Protected && bCancelPreserved,
			FString::Printf(TEXT("result=%d queuePreserved=%d activeSeq=%llu"), int32(CancelFb.Result), bCancelPreserved ? 1 : 0,
				AfterCancel.bHasActive ? static_cast<unsigned long long>(AfterCancel.Active.Sequence) : 0ull));
		GP3.Elapsed = 0.0;
		GP3.bActive = true;
	}

	void RunP3Probe(const TArray<FString>& Args, UWorld* World)
	{
		if (!World || World->WorldType != EWorldType::PIE)
		{
			return;
		}
		if (URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>())
		{
			StartP3Probe(*System, World);
		}
	}
}

static void ResetP3Probe()
{
	GP3 = FP3ProbeState{};
}

static void TickP3Probe(URTSSquadMovementSubsystem& System, float DeltaTime)
{
	if (!GP3.bActive || GP3.System.Get() != &System)
	{
		return;
	}
	UWorld* World = System.GetWorld();
	if (!World)
	{
		return;
	}
	GP3.Elapsed += DeltaTime;
	if (GP3.Elapsed < 2.0)
	{
		return;
	}
	int32 Moved = 0;
	double MinDisp = 1.e9;
	double MaxDisp = 0.0;
	FString PerMember;
	for (int32 I = 0; I < GP3.Starts.Num(); ++I)
	{
		const AActor* Actor = GP3.Members.IsValidIndex(I) ? GP3.Members[I].Get() : nullptr;
		const double Disp = Actor ? FVector::Dist2D(Actor->GetActorLocation(), GP3.Starts[I]) : 0.0;
		Moved += Actor && Disp >= 40.0 ? 1 : 0;
		MinDisp = FMath::Min(MinDisp, Disp);
		MaxDisp = FMath::Max(MaxDisp, Disp);
		PerMember += FString::Printf(TEXT("%s%.0f"), I > 0 ? TEXT(",") : TEXT(""), Disp);
	}
	const FRTSSquadQueueSnapshot Snap = System.GetQueueSnapshot(GP3.Group);
	P3Check(World, TEXT("red_team_moved"), Moved == 6 && MinDisp >= 40.0 && MaxDisp >= 100.0,
		FString::Printf(TEXT("moved=%d/6 min=%.1f max=%.1f disp=[%s] activeSeq=%llu"), Moved, MinDisp, MaxDisp, *PerMember,
			Snap.bHasActive ? static_cast<unsigned long long>(Snap.Active.Sequence) : 0ull));
	FRTSSquadOrder AiStop;
	AiStop.Type = ERTSSquadOrderType::Stop;
	AiStop.Source = ERTSSquadOrderSource::AI;
	const FRTSSquadFeedback StopFb = System.SubmitOrder(GP3.Group, AiStop);
	P3Check(World, TEXT("ai_stop_allowed"), StopFb.Result == ERTSSquadOrderResult::Stopped,
		FString::Printf(TEXT("result=%d"), int32(StopFb.Result)));
	P3Check(World, TEXT("summary"), GP3.Failed == 0, FString::Printf(TEXT("group=%s checks=%d failed=%d"),
		*GP3.Group.ToString(), GP3.Checks, GP3.Failed));
	GP3.bActive = false;
}

static FAutoConsoleCommandWithWorldAndArgs P3ProbeCommand(TEXT("RTS.P3MoveProbe"),
	TEXT("PIE validation: enemy squad AI move, player command rejection without clearing the order, actual displacement"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunP3Probe));
#endif
