// Frontline NavLab experiment (development CVar, only active on /Game/Maps/Test_Baseline_NavLab).
// Frontline combat hybrid pathfinding V2 (RTS.NavCombat, only active on /Game/Maps/Test_Combat).
// Independent implementation: Recast path adoption + 2D ORCA velocity half-planes.
#include "NavigationSystem.h"
#include "NavigationData.h"
#include "NavigationPath.h"
#include "AI/Navigation/NavigationTypes.h"
#include "HAL/IConsoleManager.h"
#include "Engine/World.h"
#include "UObject/Package.h"
#include "Kismet/KismetSystemLibrary.h"

namespace RTSNavLab
{
	static TAutoConsoleVariable<int32> CVarNavLabMode(
		TEXT("RTS.NavLab"),
		0,
		TEXT("Frontline NavLab experiment: 0=original, 1=NavMesh paths only, 2=NavMesh+ORCA. Only active on Test_Baseline_NavLab."),
		ECVF_Cheat);

	static TAutoConsoleVariable<int32> CVarNavCombatMode(
		TEXT("RTS.NavCombat"),
		3,
		TEXT("Frontline Test_Combat hybrid pathfinding V2: 0=original, 3=hybrid V2 (default). Only 0 and 3 are accepted; only active on /Game/Maps/Test_Combat."),
		ECVF_Cheat);

	struct FStats
	{
		uint64 NavRequests = 0;
		uint64 NavSegQueries = 0;
		uint64 NavApplied = 0;
		uint64 NavAppliedPoints = 0;
		uint64 NavFallback = 0;
		uint64 NavFailNoSys = 0;
		uint64 NavFailNoData = 0;
		uint64 NavFailQuery = 0;
		uint64 NavFailPartial = 0;
		uint64 NavFailClearance = 0;
		uint64 NavFailEmpty = 0;
		uint64 NavBypassLocalDetour = 0;
		uint64 NavCorridorRequests = 0;
		uint64 NavCorridorApplied = 0;

		uint64 OrcaSubsteps = 0;
		uint64 OrcaMemberCalls = 0;
		uint64 OrcaSolves = 0;
		uint64 OrcaUnchanged = 0;
		uint64 OrcaChanged = 0;
		uint64 OrcaApplied = 0;
		uint64 OrcaInfeasible = 0;
		uint64 OrcaSafetyFallback = 0;
		uint64 OrcaZeroFallback = 0;
		uint64 OrcaBypassHold = 0;
		uint64 OrcaBypassNoSnapshot = 0;
		uint64 OrcaBypassZeroPref = 0;
		double OrcaDisplacementSum = 0.0;
		double OrcaPreferredSum = 0.0;
		double OrcaMaxTurnDeg = 0.0;

		// Mode 3 hybrid dispatch counters (only incremented while mode 3 is active).
		uint64 Mode3Channel = 0;
		uint64 Mode3Homing = 0;
		uint64 Mode3NoRisk = 0;
		uint64 Mode3OrcaSolved = 0;
		uint64 Mode3OrcaChanged = 0;
		uint64 Mode3OrcaApplied = 0;
		uint64 Mode3OrcaFallback = 0;
		uint64 Mode3OrcaInfeasible = 0;
		uint64 Mode3OrcaUnchanged = 0;
		uint64 Mode3ReplacedOrders = 0;
		uint64 Mode3ReplacedNavFallback = 0;
		uint64 Mode3ReplacedAvoidFallback = 0;
		double Mode3AppliedDispSum = 0.0;
		double Mode3CommandDispSum = 0.0;
		double Mode3MaxAppliedDisp = 0.0;
	};

	struct FSnapshotAgent
	{
		TWeakObjectPtr<AActor> Actor;
		FVector Pos = FVector::ZeroVector;
		FVector Vel = FVector::ZeroVector;
	};

	struct FPrevAgent
	{
		FVector Pos = FVector::ZeroVector;
		float Dt = 0.0f;
		bool bValid = false;
	};

	static TWeakObjectPtr<UWorld> GStatsWorld;
	static FStats GStats;
	static TArray<FSnapshotAgent> GSnapshot;
	static TMap<TWeakObjectPtr<AActor>, FPrevAgent> GPrevAgents;
	static TMap<TWeakObjectPtr<UWorld>, TMap<FName, uint64>> GMode3ReplacedOrders;

	inline void ClearSnapshot()
	{
		GSnapshot.Reset();
		GPrevAgents.Reset();
	}

	static TWeakObjectPtr<UWorld> GMapKindWorld;
	static uint8 GMapKind = 0; // 1=NavLab map, 2=Test_Combat, 3=other

	// Exact package match after stripping the PIE prefix; cached per World so hot member paths do no string work.
	inline uint8 GetMapKind(const UWorld* World)
	{
		if (!World)
		{
			return 0;
		}
		if (GMapKindWorld.Get() != World)
		{
			const UObject* Outer = World->GetOutermost();
			const FString Package = Outer ? UWorld::RemovePIEPrefix(Outer->GetName()) : FString();
			GMapKind = Package == TEXT("/Game/Maps/Test_Baseline_NavLab") ? 1 : (Package == TEXT("/Game/Maps/Test_Combat") ? 2 : 3);
			GMapKindWorld = const_cast<UWorld*>(World);
		}
		return GMapKind;
	}

	inline bool IsNavLabMap(const UWorld* World)
	{
		return GetMapKind(World) == 1;
	}

	inline bool IsCombatMap(const UWorld* World)
	{
		return GetMapKind(World) == 2;
	}

	inline int32 GetNavLabMode()
	{
		return FMath::Clamp(CVarNavLabMode.GetValueOnGameThread(), 0, 3);
	}

	// Only 0 (original) and 3 (hybrid V2) are accepted; any other value behaves as 0.
	inline int32 GetCombatMode()
	{
		return CVarNavCombatMode.GetValueOnGameThread() == 3 ? 3 : 0;
	}

	inline int32 GetMode(const UWorld* World)
	{
		if (IsNavLabMap(World))
		{
			return GetNavLabMode();
		}
		if (IsCombatMap(World))
		{
			return GetCombatMode();
		}
		return 0;
	}

	inline bool NavEnabled(const UWorld* World)
	{
		if (!World)
		{
			return false;
		}
		if (IsNavLabMap(World))
		{
			return GetNavLabMode() >= 1;
		}
		if (IsCombatMap(World))
		{
			return GetCombatMode() == 3;
		}
		return false;
	}

	inline bool OrcaEnabled(const UWorld* World)
	{
		if (!World)
		{
			return false;
		}
		if (IsNavLabMap(World))
		{
			const int32 Mode = GetNavLabMode();
			return Mode == 2 || Mode == 3;
		}
		if (IsCombatMap(World))
		{
			return GetCombatMode() == 3;
		}
		return false;
	}

	inline FStats& StatsFor(UWorld* World)
	{
		if (GStatsWorld.Get() != World)
		{
			GStats = FStats{};
			GStatsWorld = World;
			ClearSnapshot();
			GMode3ReplacedOrders.Reset();
		}
		return GStats;
	}

	inline FStats* PeekStats(UWorld* World)
	{
		return GStatsWorld.Get() == World ? &GStats : nullptr;
	}

	inline void Reset(UWorld* World)
	{
		GStats = FStats{};
		GStatsWorld = World;
		ClearSnapshot();
		GMode3ReplacedOrders.Reset();
	}

	// ---- Snapshot: positions and actual last-substep velocities, rebuilt before every substep. ----
	template <typename TMembershipMap>
	inline void BeginSubstep(UWorld* World, float Dt, const TMembershipMap& Membership)
	{
		if (!OrcaEnabled(World))
		{
			ClearSnapshot();
			return;
		}
		FStats& S = StatsFor(World);
		++S.OrcaSubsteps;
		GSnapshot.Reset();
		TMap<TWeakObjectPtr<AActor>, FPrevAgent> NextPrev;
		for (const auto& Pair : Membership)
		{
			AActor* Actor = Pair.Key.Get();
			if (!Actor)
			{
				continue;
			}
			const FVector Pos = Actor->GetActorLocation();
			FVector Vel = FVector::ZeroVector;
			if (const FPrevAgent* Prev = GPrevAgents.Find(Pair.Key))
			{
				if (Prev->bValid && Prev->Dt > 1e-5f)
				{
					Vel = (Pos - Prev->Pos) / Prev->Dt;
				}
			}
			FSnapshotAgent Entry;
			Entry.Actor = Pair.Key;
			Entry.Pos = Pos;
			Entry.Vel = Vel;
			GSnapshot.Add(Entry);
			FPrevAgent Next;
			Next.Pos = Pos;
			Next.Dt = Dt;
			Next.bValid = true;
			NextPrev.Add(Pair.Key, Next);
		}
		GPrevAgents = MoveTemp(NextPrev);
	}

	inline bool SnapshotOf(UWorld* World, const AActor* Actor, FVector& OutPos, FVector& OutVel)
	{
		for (const FSnapshotAgent& Entry : GSnapshot)
		{
			if (Entry.Actor.Get() == Actor)
			{
				OutPos = Entry.Pos;
				OutVel = Entry.Vel;
				return true;
			}
		}
		return false;
	}

	// ---- Recast path helpers ----
	inline void RecordNavFail(FStats& S, int32 Code)
	{
		switch (Code)
		{
		case 1: ++S.NavFailNoSys; break;
		case 2: ++S.NavFailNoData; break;
		case 4: ++S.NavFailPartial; break;
		default: ++S.NavFailQuery; break;
		}
	}

	// Optional Query: the same planner query (including dynamic vehicle hulls / radius) used to
	// validate Recast legs; nullptr keeps the original default 130 cm infantry check.
	inline bool ValidateNavSegment(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery* Query = nullptr)
	{
		const double Len = FVector::Dist2D(From, To);
		const int32 Steps = FMath::Max(1, FMath::CeilToInt(Len / 40.0));
		const double MaxStep = Query ? Query->MaxStep : FRTSFormationPlanner::MaxStep;
		FVector Prev = From;
		for (int32 I = 1; I <= Steps; ++I)
		{
			FVector Point = FMath::Lerp(From, To, static_cast<double>(I) / Steps);
			if (!FRTSFormationPlanner::ProjectGround(World, Point, MaxStep, Point)
				|| !(Query ? FRTSFormationPlanner::CanStep(World, Prev, Point, *Query) : FRTSFormationPlanner::CanStep(World, Prev, Point)))
			{
				return false;
			}
			Prev = Point;
		}
		return true;
	}

	inline bool GroundAndValidatePath(UWorld& World, const FVector& Start, const TArray<FVector>& Candidate, TArray<FVector>& OutPath, const FRTSFormationQuery* Query = nullptr)
	{
		OutPath.Reset();
		FVector Prev = Start;
		for (const FVector& Raw : Candidate)
		{
			FVector Point = Raw;
			if (!FRTSFormationPlanner::ProjectGround(World, Point, 48.0, Point))
			{
				return false;
			}
			if (FVector::DistSquared2D(Prev, Point) < 1e-4 && FMath::Abs(Prev.Z - Point.Z) < 8.0)
			{
				continue;
			}
			if (!ValidateNavSegment(World, Prev, Point, Query))
			{
				return false;
			}
			OutPath.Add(Point);
			Prev = Point;
		}
		return !OutPath.IsEmpty();
	}

	inline bool QueryRecast(UWorld& World, const FVector& Start, const FVector& Goal, TArray<FVector>& OutRaw, int32& OutFailCode)
	{
		OutRaw.Reset();
		UNavigationSystemV1* NavSys = UNavigationSystemV1::GetCurrent(&World);
		if (!NavSys)
		{
			OutFailCode = 1;
			return false;
		}
		ANavigationData* NavData = NavSys->GetDefaultNavDataInstance(FNavigationSystem::DontCreate);
		if (!NavData)
		{
			OutFailCode = 2;
			return false;
		}
		FPathFindingQuery Query(&World, *NavData, Start, Goal, nullptr, nullptr, TNumericLimits<FVector::FReal>::Max(), true);
		Query.SetAllowPartialPaths(false);
		Query.SetRequireNavigableEndLocation(true);
		const FPathFindingResult Result = NavSys->FindPathSync(Query, EPathFindingMode::Regular);
		if (Result.IsPartial() || (Result.Path.IsValid() && Result.Path->IsPartial()))
		{
			OutFailCode = 4;
			return false;
		}
		if (!Result.IsSuccessful() || !Result.Path.IsValid())
		{
			OutFailCode = 3;
			return false;
		}
		const TArray<FNavPathPoint>& Points = Result.Path->GetPathPoints();
		if (Points.IsEmpty())
		{
			OutFailCode = 5;
			return false;
		}
		OutRaw.Reserve(Points.Num());
		for (const FNavPathPoint& Point : Points)
		{
			OutRaw.Add(Point.Location);
		}
		return true;
	}

	inline bool BuildNavLeg(UWorld& World, const FVector& Start, const FVector& Goal, TArray<FVector>& OutLeg, const FRTSFormationQuery* Query = nullptr)
	{
		FStats& S = StatsFor(&World);
		++S.NavSegQueries;
		TArray<FVector> Raw;
		int32 FailCode = 0;
		if (!QueryRecast(World, Start, Goal, Raw, FailCode))
		{
			if (FailCode == 5)
			{
				++S.NavFailEmpty;
			}
			else
			{
				RecordNavFail(S, FailCode);
			}
			return false;
		}
		TArray<FVector> Candidate;
		Candidate.Reserve(Raw.Num() + 1);
		for (int32 I = 0; I < Raw.Num(); ++I)
		{
			if (I == 0 && FVector::Dist2D(Raw[I], Start) <= 1.0)
			{
				continue;
			}
			if (I == Raw.Num() - 1)
			{
				Candidate.Add(Goal);
			}
			else
			{
				Candidate.Add(Raw[I]);
			}
		}
		if (Candidate.IsEmpty() || FVector::Dist2D(Candidate.Last(), Goal) > 1.0)
		{
			Candidate.Add(Goal);
		}
		if (!GroundAndValidatePath(World, Start, Candidate, OutLeg, Query))
		{
			++S.NavFailClearance;
			return false;
		}
		return true;
	}

	// Replace a single original FindPath request with a full non-partial Recast path.
	inline bool TryBuildNavPath(UWorld& World, const FVector& Start, const FVector& Goal, TArray<FVector>& OutPath, const FRTSFormationQuery* Query = nullptr)
	{
		if (!NavEnabled(&World))
		{
			return false;
		}
		FStats& S = StatsFor(&World);
		++S.NavRequests;
		TArray<FVector> Leg;
		if (!BuildNavLeg(World, Start, Goal, Leg, Query))
		{
			++S.NavFallback;
			return false;
		}
		OutPath = MoveTemp(Leg);
		++S.NavApplied;
		S.NavAppliedPoints += OutPath.Num();
		return true;
	}

	// Replace a preset corridor path: Recast is queried per original corner segment and concatenated.
	inline bool TryBuildNavCorridorPath(UWorld& World, const FVector& Start, const TArray<FVector>& Corners, TArray<FVector>& OutPath, const FRTSFormationQuery* Query = nullptr)
	{
		if (!NavEnabled(&World))
		{
			return false;
		}
		FStats& S = StatsFor(&World);
		++S.NavRequests;
		++S.NavCorridorRequests;
		TArray<FVector> Full;
		FVector LegStart = Start;
		for (const FVector& Corner : Corners)
		{
			if (FVector::Dist2D(LegStart, Corner) <= 1.0)
			{
				LegStart = Corner;
				continue;
			}
			TArray<FVector> Leg;
			if (!BuildNavLeg(World, LegStart, Corner, Leg, Query))
			{
				++S.NavFallback;
				return false;
			}
			for (const FVector& Point : Leg)
			{
				Full.Add(Point);
			}
			LegStart = Corner;
		}
		TArray<FVector> Verified;
		if (Full.IsEmpty() || !GroundAndValidatePath(World, Start, Full, Verified, Query))
		{
			++S.NavFailClearance;
			++S.NavFallback;
			return false;
		}
		OutPath = MoveTemp(Verified);
		++S.NavApplied;
		++S.NavCorridorApplied;
		S.NavAppliedPoints += OutPath.Num();
		return true;
	}

	inline void CountNavBypassLocalDetour(UWorld* World)
	{
		++StatsFor(World).NavBypassLocalDetour;
	}

	// ---- 2D ORCA ----
	struct FOrcaNeighbor
	{
		FVector Pos = FVector::ZeroVector;
		FVector Vel = FVector::ZeroVector;
		double Responsibility = 0.5;
	};

	struct FLine
	{
		FVector Point = FVector::ZeroVector;
		FVector Dir = FVector(0.0, 1.0, 0.0);
	};

	struct FHalfPlane
	{
		FVector N = FVector::ZeroVector;
		double B = 0.0;
	};

	enum class EOrcaSolveStatus : uint8
	{
		FeasibleUnchanged,
		FeasibleChanged,
		Infeasible
	};

	inline double Det2D(const FVector& A, const FVector& B)
	{
		return A.X * B.Y - A.Y * B.X;
	}

	inline bool SatisfiesHalfPlane(const FHalfPlane& H, const FVector& V, double Tol)
	{
		return H.N.X * V.X + H.N.Y * V.Y <= H.B + Tol;
	}

	// Incremental 2D LP inside the speed circle: each half-plane is enforced exactly on its
	// boundary line, reducing the remaining constraints to an interval on that line.
	inline bool SolveVelocityLP(const TArray<FLine>& Lines, const FVector& Pref, double MaxSpeed, FVector& OutVelocity)
	{
		TArray<FHalfPlane, TInlineAllocator<32>> Planes;
		Planes.Reserve(Lines.Num());
		for (const FLine& Line : Lines)
		{
			FVector Dir = Line.Dir;
			Dir.Z = 0.0;
			const double DirLen = Dir.Size2D();
			if (DirLen < 1e-9)
			{
				continue;
			}
			Dir /= DirLen;
			const FVector Normal(Dir.Y, -Dir.X, 0.0);
			const double Bound = Normal.X * Line.Point.X + Normal.Y * Line.Point.Y;
			FHalfPlane Plane;
			Plane.N = Normal;
			Plane.B = Bound;
			Planes.Add(Plane);
		}
		FVector Opt = Pref;
		Opt.Z = 0.0;
		const double PrefLen = Opt.Size2D();
		if (PrefLen > MaxSpeed && PrefLen > 1e-9)
		{
			Opt *= MaxSpeed / PrefLen;
		}
		for (int32 I = 0; I < Planes.Num(); ++I)
		{
			if (SatisfiesHalfPlane(Planes[I], Opt, 1e-7))
			{
				continue;
			}
			const FVector N = Planes[I].N;
			const double B = Planes[I].B;
			const FVector P0 = N * B;
			const FVector D(-N.Y, N.X, 0.0);
			const double Rem = MaxSpeed * MaxSpeed - B * B;
			if (Rem < -1e-6)
			{
				return false;
			}
			const double Root = FMath::Sqrt(FMath::Max(0.0, Rem));
			double TMin = -Root;
			double TMax = Root;
			for (int32 J = 0; J < I; ++J)
			{
				const double A = Planes[J].N.X * D.X + Planes[J].N.Y * D.Y;
				const double Rhs = Planes[J].B - (Planes[J].N.X * P0.X + Planes[J].N.Y * P0.Y);
				if (FMath::Abs(A) < 1e-9)
				{
					if (Rhs < -1e-6)
					{
						return false;
					}
				}
				else if (A > 0.0)
				{
					TMax = FMath::Min(TMax, Rhs / A);
				}
				else
				{
					TMin = FMath::Max(TMin, Rhs / A);
				}
				if (TMin > TMax + 1e-6)
				{
					return false;
				}
			}
			const double TWant = (Pref.X - P0.X) * D.X + (Pref.Y - P0.Y) * D.Y;
			const double T = FMath::Clamp(TWant, TMin, TMax);
			Opt = P0 + D * T;
			Opt.Z = 0.0;
		}
		const double OptLen = Opt.Size2D();
		if (OptLen > MaxSpeed + 1e-4 && OptLen > 1e-9)
		{
			Opt *= MaxSpeed / OptLen;
		}
		for (const FHalfPlane& Plane : Planes)
		{
			if (!SatisfiesHalfPlane(Plane, Opt, 1e-3))
			{
				return false;
			}
		}
		OutVelocity = Opt;
		return true;
	}

	inline EOrcaSolveStatus SolveOrca(UWorld* World, const FVector& SelfPos, const FVector& PrefVel, double Dt,
		const TArray<FOrcaNeighbor>& Neighbors, double Radius, double TimeHorizon, FVector& OutVelocity)
	{
		FStats& S = StatsFor(World);
		++S.OrcaSolves;
		const FVector Pref2D(PrefVel.X, PrefVel.Y, 0.0);
		const double MaxSpeed = Pref2D.Size2D();
		if (MaxSpeed < 1e-4)
		{
			OutVelocity = FVector::ZeroVector;
			++S.OrcaUnchanged;
			return EOrcaSolveStatus::FeasibleUnchanged;
		}
		const double InvTau = 1.0 / FMath::Max(TimeHorizon, 1e-3);
		const double Combined = FMath::Max(2.0 * Radius, 1.0);
		const double CombinedSq = Combined * Combined;
		TArray<FLine> Lines;
		for (const FOrcaNeighbor& Neighbor : Neighbors)
		{
			FVector P(Neighbor.Pos.X - SelfPos.X, Neighbor.Pos.Y - SelfPos.Y, 0.0);
			const double DistSq = P.SizeSquared2D();
			const double NeighborSpeed = FVector2D(Neighbor.Vel.X, Neighbor.Vel.Y).Size();
			const double Reach = Combined + TimeHorizon * (MaxSpeed + NeighborSpeed) + 1.0;
			if (DistSq > Reach * Reach)
			{
				continue;
			}
			const FVector VelB(Neighbor.Vel.X, Neighbor.Vel.Y, 0.0);
			const FVector RelVel = Pref2D - VelB;
			FVector U = FVector::ZeroVector;
			FVector Dir(0.0, 1.0, 0.0);
			if (DistSq > CombinedSq)
			{
				const FVector W = RelVel - P * InvTau;
				const double WLenSq = W.SizeSquared2D();
				const double Dot1 = W.X * P.X + W.Y * P.Y;
				if (Dot1 < 0.0 && Dot1 * Dot1 > CombinedSq * WLenSq)
				{
					const double WLen = FMath::Sqrt(FMath::Max(WLenSq, 1e-18));
					const FVector UnitW = W / WLen;
					Dir = FVector(UnitW.Y, -UnitW.X, 0.0);
					U = UnitW * (Combined * InvTau - WLen);
				}
				else
				{
					const double Leg = FMath::Sqrt(FMath::Max(0.0, DistSq - CombinedSq));
					if (Det2D(P, W) > 0.0)
					{
						Dir = FVector(P.X * Leg - P.Y * Combined, P.X * Combined + P.Y * Leg, 0.0) / DistSq;
					}
					else
					{
						Dir = -FVector(P.X * Leg + P.Y * Combined, -P.X * Combined + P.Y * Leg, 0.0) / DistSq;
					}
					const double DirLen = Dir.Size2D();
					if (DirLen > 1e-12)
					{
						Dir /= DirLen;
					}
					else
					{
						Dir = FVector(0.0, 1.0, 0.0);
					}
					const double Dot2 = RelVel.X * Dir.X + RelVel.Y * Dir.Y;
					U = Dir * Dot2 - RelVel;
				}
			}
			else
			{
				const double InvDt = 1.0 / FMath::Max(Dt, 1e-5);
				const FVector W = RelVel - P * InvDt;
				const double WLen = W.Size2D();
				FVector UnitW;
				if (WLen > 1e-9)
				{
					UnitW = W / WLen;
				}
				else
				{
					const double PLen = P.Size2D();
					UnitW = PLen > 1e-9 ? P / PLen : FVector(1.0, 0.0, 0.0);
				}
				Dir = FVector(UnitW.Y, -UnitW.X, 0.0);
				U = UnitW * (Combined * InvDt - WLen);
			}
			const double DirLen = Dir.Size2D();
			if (DirLen < 1e-9)
			{
				continue;
			}
			Dir /= DirLen;
			FLine Line;
			Line.Point = Pref2D + U * Neighbor.Responsibility;
			Line.Dir = Dir;
			Lines.Add(Line);
		}
		FVector Solved;
		if (!SolveVelocityLP(Lines, Pref2D, MaxSpeed, Solved))
		{
			++S.OrcaInfeasible;
			return EOrcaSolveStatus::Infeasible;
		}
		OutVelocity = Solved;
		if ((Solved - Pref2D).SizeSquared2D() <= 0.25)
		{
			++S.OrcaUnchanged;
			return EOrcaSolveStatus::FeasibleUnchanged;
		}
		++S.OrcaChanged;
		return EOrcaSolveStatus::FeasibleChanged;
	}

	inline void CountOrcaMemberCall(UWorld* World)
	{
		++StatsFor(World).OrcaMemberCalls;
	}

	inline void CountOrcaBypassHold(UWorld* World)
	{
		++StatsFor(World).OrcaBypassHold;
	}

	inline void CountOrcaBypassNoSnapshot(UWorld* World)
	{
		++StatsFor(World).OrcaBypassNoSnapshot;
	}

	inline void CountOrcaBypassZeroPref(UWorld* World)
	{
		++StatsFor(World).OrcaBypassZeroPref;
	}

	inline void CountOrcaSafetyFallback(UWorld* World)
	{
		++StatsFor(World).OrcaSafetyFallback;
	}

	inline void CountOrcaFallbackZero(UWorld* World)
	{
		++StatsFor(World).OrcaZeroFallback;
	}

	inline void RecordOrcaApplied(UWorld* World, const FVector& PreferredVel, const FVector& SolvedVel, const FVector& AppliedDelta, double PreferredStep)
	{
		FStats& S = StatsFor(World);
		++S.OrcaApplied;
		S.OrcaDisplacementSum += AppliedDelta.Size2D();
		S.OrcaPreferredSum += PreferredStep;
		const FVector A = PreferredVel.GetSafeNormal2D();
		const FVector B = SolvedVel.GetSafeNormal2D();
		if (!A.IsNearlyZero() && !B.IsNearlyZero())
		{
			const double Dot = FMath::Clamp(static_cast<double>(FVector::DotProduct(A, B)), -1.0, 1.0);
			S.OrcaMaxTurnDeg = FMath::Max(S.OrcaMaxTurnDeg, FMath::RadiansToDegrees(FMath::Acos(Dot)));
		}
	}

	inline void CountMode3Channel(UWorld* World)
	{
		++StatsFor(World).Mode3Channel;
	}

	inline void CountMode3Homing(UWorld* World)
	{
		++StatsFor(World).Mode3Homing;
	}

	inline void CountMode3NoRisk(UWorld* World)
	{
		++StatsFor(World).Mode3NoRisk;
	}

	inline void CountMode3OrcaSolve(UWorld* World)
	{
		++StatsFor(World).Mode3OrcaSolved;
	}

	inline void CountMode3OrcaChanged(UWorld* World)
	{
		++StatsFor(World).Mode3OrcaChanged;
	}

	inline void CountMode3OrcaFallback(UWorld* World)
	{
		++StatsFor(World).Mode3OrcaFallback;
	}

	inline void CountMode3OrcaInfeasible(UWorld* World)
	{
		++StatsFor(World).Mode3OrcaInfeasible;
	}

	inline void CountMode3OrcaUnchanged(UWorld* World)
	{
		++StatsFor(World).Mode3OrcaUnchanged;
	}

	inline bool Mode3Active(const UWorld* World)
	{
		if (!World)
		{
			return false;
		}
		if (IsNavLabMap(World))
		{
			return GetNavLabMode() == 3;
		}
		return IsCombatMap(World) && GetCombatMode() == 3;
	}

	inline void MarkMode3ReplacedOrder(UWorld* World, FName Group, uint64 Sequence)
	{
		if (!Mode3Active(World) || Group.IsNone() || Sequence == 0)
		{
			return;
		}
		FStats& S = StatsFor(World);
		GMode3ReplacedOrders.FindOrAdd(TWeakObjectPtr<UWorld>(World)).Add(Group, Sequence);
		++S.Mode3ReplacedOrders;
	}

	inline bool IsMode3ReplacedFallback(UWorld* World, FName Group, uint64 Sequence)
	{
		if (!Mode3Active(World) || Group.IsNone() || Sequence == 0 || GStatsWorld.Get() != World)
		{
			return false;
		}
		const TMap<FName, uint64>* ByGroup = GMode3ReplacedOrders.Find(TWeakObjectPtr<UWorld>(World));
		if (!ByGroup)
		{
			return false;
		}
		const uint64* Active = ByGroup->Find(Group);
		return Active && *Active == Sequence;
	}

	inline void ClearMode3Order(UWorld* World, FName Group, uint64 Sequence)
	{
		if (!World || Group.IsNone() || Sequence == 0)
		{
			return;
		}
		const TWeakObjectPtr<UWorld> WorldKey(World);
		TMap<FName, uint64>* ByGroup = GMode3ReplacedOrders.Find(WorldKey);
		if (!ByGroup)
		{
			return;
		}
		const uint64* Active = ByGroup->Find(Group);
		if (Active && *Active == Sequence)
		{
			ByGroup->Remove(Group);
			if (ByGroup->IsEmpty())
			{
				GMode3ReplacedOrders.Remove(WorldKey);
			}
		}
	}

	inline void ResetAgentPrediction(UWorld* World, const AActor* Actor)
	{
		if (!World || !Actor || GStatsWorld.Get() != World)
		{
			return;
		}
		const TWeakObjectPtr<AActor> ActorKey(const_cast<AActor*>(Actor));
		GPrevAgents.Remove(ActorKey);
		for (FSnapshotAgent& Entry : GSnapshot)
		{
			if (Entry.Actor == ActorKey)
			{
				Entry.Vel = FVector::ZeroVector;
			}
		}
	}

	inline void CountMode3ReplacedNavFallback(UWorld* World)
	{
		++StatsFor(World).Mode3ReplacedNavFallback;
	}

	inline void CountMode3ReplacedAvoidFallback(UWorld* World)
	{
		++StatsFor(World).Mode3ReplacedAvoidFallback;
	}

	inline void RecordMode3OrcaApplied(UWorld* World, double MeasuredDisp, double CommandDisp)
	{
		FStats& S = StatsFor(World);
		++S.Mode3OrcaApplied;
		S.Mode3AppliedDispSum += MeasuredDisp;
		S.Mode3CommandDispSum += CommandDisp;
		S.Mode3MaxAppliedDisp = FMath::Max(S.Mode3MaxAppliedDisp, MeasuredDisp);
	}

	// Geometric narrow-passage check: both lateral escape directions are blocked by static geometry.
	inline bool IsNarrowLocation(UWorld& World, const FVector& From, const FVector& Heading)
	{
		FVector Dir = Heading.GetSafeNormal2D();
		if (Dir.IsNearlyZero())
		{
			Dir = FVector::ForwardVector;
		}
		const FVector Side(-Dir.Y, Dir.X, 0.0);
		const double ProbeDistance = FRTSFormationPlanner::Radius * 2.0;
		const auto SideBlocked = [&](const FVector& Direction) -> bool
		{
			FVector Probe = From + Direction * ProbeDistance;
			if (!FRTSFormationPlanner::ProjectGround(World, Probe, FRTSFormationPlanner::MaxStep, Probe))
			{
				return true;
			}
			return !FRTSFormationPlanner::CanStep(World, From, Probe);
		};
		return SideBlocked(Side) && SideBlocked(-Side);
	}

	inline void PrintReport(UWorld* World, const TCHAR* Tag)
	{
		if (!World)
		{
			return;
		}
		const FStats* S = PeekStats(World);
		const int32 Mode = GetMode(World);
		const int32 NavLabMap = IsNavLabMap(World) ? 1 : 0;
		const int32 CombatMap = IsCombatMap(World) ? 1 : 0;
		FString Text;
		if (!S)
		{
			Text = FString::Printf(TEXT("[RTSNavLab] %s mode=%d navlab=%d combat=%d stats=none"),
				Tag, Mode, NavLabMap, CombatMap);
		}
		else
		{
			const uint64 BypassEarly = S->OrcaMemberCalls > S->OrcaSolves ? S->OrcaMemberCalls - S->OrcaSolves : 0;
			Text = FString::Printf(
				TEXT("[RTSNavLab] %s mode=%d navlab=%d combat=%d | nav req=%llu seg=%llu applied=%llu pts=%llu fallback=%llu corridor=%llu/%llu fail[nosys=%llu nodata=%llu query=%llu partial=%llu clearance=%llu empty=%llu] bypass[localDetour=%llu] | orca substeps=%llu memberCalls=%llu solves=%llu unchanged=%llu changed=%llu applied=%llu infeasible=%llu safetyFallback=%llu zeroFallback=%llu bypass[hold=%llu nosnap=%llu zeroPref=%llu early=%llu] disp=%.1fcm pref=%.1fcm maxTurn=%.1fdeg"),
				Tag, Mode, NavLabMap, CombatMap,
				static_cast<unsigned long long>(S->NavRequests),
				static_cast<unsigned long long>(S->NavSegQueries),
				static_cast<unsigned long long>(S->NavApplied),
				static_cast<unsigned long long>(S->NavAppliedPoints),
				static_cast<unsigned long long>(S->NavFallback),
				static_cast<unsigned long long>(S->NavCorridorApplied),
				static_cast<unsigned long long>(S->NavCorridorRequests),
				static_cast<unsigned long long>(S->NavFailNoSys),
				static_cast<unsigned long long>(S->NavFailNoData),
				static_cast<unsigned long long>(S->NavFailQuery),
				static_cast<unsigned long long>(S->NavFailPartial),
				static_cast<unsigned long long>(S->NavFailClearance),
				static_cast<unsigned long long>(S->NavFailEmpty),
				static_cast<unsigned long long>(S->NavBypassLocalDetour),
				static_cast<unsigned long long>(S->OrcaSubsteps),
				static_cast<unsigned long long>(S->OrcaMemberCalls),
				static_cast<unsigned long long>(S->OrcaSolves),
				static_cast<unsigned long long>(S->OrcaUnchanged),
				static_cast<unsigned long long>(S->OrcaChanged),
				static_cast<unsigned long long>(S->OrcaApplied),
				static_cast<unsigned long long>(S->OrcaInfeasible),
				static_cast<unsigned long long>(S->OrcaSafetyFallback),
				static_cast<unsigned long long>(S->OrcaZeroFallback),
				static_cast<unsigned long long>(S->OrcaBypassHold),
				static_cast<unsigned long long>(S->OrcaBypassNoSnapshot),
				static_cast<unsigned long long>(S->OrcaBypassZeroPref),
				static_cast<unsigned long long>(BypassEarly),
				S->OrcaDisplacementSum,
				S->OrcaPreferredSum,
				S->OrcaMaxTurnDeg);
			if (Mode == 3)
			{
				Text += FString::Printf(
					TEXT(" | m3[channel=%llu homing=%llu noRisk=%llu orcaSolved=%llu orcaChanged=%llu orcaApplied=%llu orcaFallback=%llu orcaInfeasible=%llu orcaUnchanged=%llu replaced=%llu replNav=%llu replAvoid=%llu disp=%.1fcm cmd=%.1fcm maxDisp=%.1fcm navApplied=%llu navFallback=%llu]"),
					static_cast<unsigned long long>(S->Mode3Channel),
					static_cast<unsigned long long>(S->Mode3Homing),
					static_cast<unsigned long long>(S->Mode3NoRisk),
					static_cast<unsigned long long>(S->Mode3OrcaSolved),
					static_cast<unsigned long long>(S->Mode3OrcaChanged),
					static_cast<unsigned long long>(S->Mode3OrcaApplied),
					static_cast<unsigned long long>(S->Mode3OrcaFallback),
					static_cast<unsigned long long>(S->Mode3OrcaInfeasible),
					static_cast<unsigned long long>(S->Mode3OrcaUnchanged),
					static_cast<unsigned long long>(S->Mode3ReplacedOrders),
					static_cast<unsigned long long>(S->Mode3ReplacedNavFallback),
					static_cast<unsigned long long>(S->Mode3ReplacedAvoidFallback),
					S->Mode3AppliedDispSum,
					S->Mode3CommandDispSum,
					S->Mode3MaxAppliedDisp,
					static_cast<unsigned long long>(S->NavApplied),
					static_cast<unsigned long long>(S->NavFallback));
			}
		}
		UKismetSystemLibrary::PrintString(World, Text, false, true);
		UE_LOG(LogRTSSquadMovement, Warning, TEXT("%s"), *Text);
	}

	inline void ConsoleStats(UWorld* World)
	{
		PrintReport(World, TEXT("STATS"));
	}

	static FAutoConsoleCommandWithWorld GNavLabStatsCommand(
		TEXT("RTS.NavLabStats"),
		TEXT("Print Frontline NavLab experiment counters for the current session."),
		FConsoleCommandWithWorldDelegate::CreateStatic(&ConsoleStats));
}
