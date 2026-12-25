#include "RTSFormationPlanner.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"

namespace
{
	constexpr double Grid = 40.0;
	constexpr int32 SearchBudget = 12000;

	const FCollisionObjectQueryParams& StaticGeometry()
	{
		static const FCollisionObjectQueryParams Objects(ECC_WorldStatic);
		return Objects;
	}

	double ShapeHalfHeight(const FRTSFormationQuery& Query, double Margin)
	{
		const double ShapeRadius = Query.Radius + Margin;
		return FMath::Max(Query.HalfHeight, ShapeRadius);
	}

	FVector ProbeCenter(const FVector& Feet, const FRTSFormationQuery& Query, double Margin)
	{
		return Feet + FVector(0, 0, Query.Clearance + ShapeHalfHeight(Query, Margin));
	}

	FCollisionShape CapsuleFor(const FRTSFormationQuery& Query, double Margin)
	{
		return FCollisionShape::MakeCapsule(Query.Radius + Margin, ShapeHalfHeight(Query, Margin));
	}

	FCollisionShape MoveBody(const FRTSFormationQuery& Query) { return CapsuleFor(Query, Query.MoveMargin); }
	FCollisionShape PathBody(const FRTSFormationQuery& Query) { return CapsuleFor(Query, Query.PathMargin); }

	double PointSegmentDistSq2D(const FVector2D& P, const FVector2D& A, const FVector2D& B)
	{
		const FVector2D AB = B - A;
		const double LenSq = AB.SizeSquared();
		const double T = LenSq > 1e-12 ? FMath::Clamp(FVector2D::DotProduct(P - A, AB) / LenSq, 0.0, 1.0) : 0.0;
		return FVector2D::DistSquared(P, A + AB * T);
	}

	bool SegmentIntersectsRect2D(const FVector2D& A, const FVector2D& B, const FVector2D& Half)
	{
		const FVector2D D = B - A;
		const double Origin[2] = {A.X, A.Y};
		const double Delta[2] = {D.X, D.Y};
		const double Extent[2] = {Half.X, Half.Y};
		double TMin = 0.0, TMax = 1.0;
		for (int32 Axis = 0; Axis < 2; ++Axis)
		{
			if (FMath::Abs(Delta[Axis]) < 1e-12)
			{
				if (Origin[Axis] < -Extent[Axis] || Origin[Axis] > Extent[Axis])
				{
					return false;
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
					return false;
				}
			}
		}
		return true;
	}

	double SegmentRectDistSq2D(const FVector& A, const FVector& B, const FRTSFormationQuery& Query)
	{
		const double YawRad = FMath::DegreesToRadians(Query.ObstacleYawDegrees);
		const double C = FMath::Cos(YawRad);
		const double S = FMath::Sin(YawRad);
		const auto ToLocal = [&](const FVector& P) -> FVector2D
		{
			const double DX = P.X - Query.ObstacleCenter.X;
			const double DY = P.Y - Query.ObstacleCenter.Y;
			return FVector2D(DX * C + DY * S, -DX * S + DY * C);
		};
		const FVector2D LA = ToLocal(A);
		const FVector2D LB = ToLocal(B);
		const FVector2D Half(FMath::Max(0.0, Query.ObstacleHalfLength), FMath::Max(0.0, Query.ObstacleHalfWidth));
		if (SegmentIntersectsRect2D(LA, LB, Half))
		{
			return 0.0;
		}
		const auto PointRectDistSq = [&](const FVector2D& P)
		{
			const double CX = FMath::Clamp(P.X, -Half.X, Half.X);
			const double CY = FMath::Clamp(P.Y, -Half.Y, Half.Y);
			const double DX = P.X - CX;
			const double DY = P.Y - CY;
			return DX * DX + DY * DY;
		};
		double Best = FMath::Min(PointRectDistSq(LA), PointRectDistSq(LB));
		const FVector2D Corners[4] = {FVector2D(Half.X, Half.Y), FVector2D(-Half.X, Half.Y), FVector2D(-Half.X, -Half.Y), FVector2D(Half.X, -Half.Y)};
		for (const FVector2D& Corner : Corners)
		{
			Best = FMath::Min(Best, PointSegmentDistSq2D(Corner, LA, LB));
		}
		return Best;
	}

	bool BlockedByDynamic(const FRTSFormationQuery& Query, const FVector& From, const FVector& To, double ActualRadius)
	{
		if (Query.DynamicObstacleTest && Query.DynamicObstacleTest(From, To, ActualRadius))
		{
			return true;
		}
		if (Query.bUseObstacleRect)
		{
			const double RadiusSq = ActualRadius * ActualRadius;
			// Hard boundary permits exact tangency.
			if (SegmentRectDistSq2D(From, To, Query) < RadiusSq - 1e-6)
			{
				return true;
			}
		}
		return false;
	}

	bool BlockedByPoint(const FRTSFormationQuery& Query, const FVector& Feet, double Margin)
	{
		return BlockedByDynamic(Query, Feet, Feet, Query.Radius + Margin);
	}

	bool BlockedBySegment(const FRTSFormationQuery& Query, const FVector& From, const FVector& To, double Margin)
	{
		return BlockedByDynamic(Query, From, To, Query.Radius + Margin);
	}

	bool IsCellClear(UWorld& World, const FVector& Feet, const FRTSFormationQuery& Query)
	{
		const double Margin = Query.PathMargin + Query.CellSafety;
		return !BlockedByPoint(Query, Feet, Margin) && !World.OverlapAnyTestByObjectType(ProbeCenter(Feet, Query, Margin), FQuat::Identity, StaticGeometry(), CapsuleFor(Query, Margin),
			FCollisionQueryParams(SCENE_QUERY_STAT(RTSCell), false));
	}

	bool SweepWith(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery& Query, double Margin, const FCollisionShape& Shape)
	{
		if (BlockedBySegment(Query, From, To, Margin))
		{
			return false;
		}
		FVector A = ProbeCenter(From, Query, Margin), B = ProbeCenter(To, Query, Margin);
		// Do not sweep the lower lip into the walkable step that was just projected.
		A.Z = B.Z = FMath::Max(A.Z, B.Z);
		return !World.SweepTestByObjectType(A, B, FQuat::Identity, StaticGeometry(), Shape,
			FCollisionQueryParams(SCENE_QUERY_STAT(RTSBody), false));
	}

	bool ClearSegment(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery& Query)
	{
		return SweepWith(World, From, To, Query, Query.MoveMargin, MoveBody(Query));
	}

	bool ClearPathSegment(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery& Query)
	{
		return SweepWith(World, From, To, Query, Query.PathMargin, PathBody(Query));
	}

	bool ClearRoute(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery& Query)
	{
		const double Distance = FVector::Dist2D(From, To);
		if (Distance > 32000.0 || !ClearPathSegment(World, From, To, Query))
		{
			return false;
		}
		const int32 Steps = FMath::Max(1, FMath::CeilToInt(Distance / 120.0));
		FVector Previous = From;
		for (int32 I = 1; I <= Steps; ++I)
		{
			FVector Next = FMath::Lerp(From, To, static_cast<double>(I) / Steps);
			Next.Z = Previous.Z;
			if (!FRTSFormationPlanner::ProjectGround(World, Next, Query.MaxStep, Next))
			{
				return false;
			}
			Previous = Next;
		}
		return FMath::Abs(Previous.Z - To.Z) < 8.0;
	}

	struct FGridNode
	{
		FVector Feet = FVector::ZeroVector;
		FIntPoint Parent = FIntPoint::ZeroValue;
		double Cost = TNumericLimits<double>::Max();
		bool bWalkable = false;
		bool bClosed = false;
	};

	struct FOpenNode
	{
		FIntPoint Cell;
		double Score;
		bool operator<(const FOpenNode& Other) const { return Score < Other.Score; }
	};
}

TArray<FVector> FRTSFormationPlanner::MakeSlots(ERTSFormation Formation, int32 Count, const FVector& Center, const FVector& Forward)
{
	FVector Axis = Forward.GetSafeNormal2D();
	if (Axis.IsNearlyZero())
	{
		Axis = FVector::ForwardVector;
	}
	const FVector Right(-Axis.Y, Axis.X, 0);
	const int32 Width = Formation == ERTSFormation::Line ? FMath::Max(1, Count) : Formation == ERTSFormation::Column ? 1 : 3;
	const double Step = Formation == ERTSFormation::Loose ? Spacing * 1.55 : Spacing;
	TArray<FVector> Slots;
	FVector Mean = FVector::ZeroVector;
	for (int32 I = 0; I < Count; ++I)
	{
		const int32 Row = I / Width;
		const int32 RowCount = FMath::Min(Width, Count - Row * Width);
		const double Stagger = Formation == ERTSFormation::Loose && Row % 2 ? 0.25 : 0.0;
		Mean += Slots.Emplace_GetRef(Step * (-Row * Axis + (I % Width - (RowCount - 1) * 0.5 + Stagger) * Right));
	}
	if (!Slots.IsEmpty())
	{
		Mean /= Slots.Num();
		for (FVector& Slot : Slots)
		{
			Slot += Center - Mean;
		}
	}
	return Slots;
}

bool FRTSFormationPlanner::ProjectGround(UWorld& World, const FVector& Near, double VerticalRange, FVector& OutFeet)
{
	FHitResult Hit;
	const FVector Vertical(0, 0, VerticalRange);
	if (!World.LineTraceSingleByObjectType(Hit, Near + Vertical, Near - Vertical, StaticGeometry(),
		FCollisionQueryParams(SCENE_QUERY_STAT(RTSGround), false)) || Hit.ImpactNormal.Z < 0.7)
	{
		return false;
	}
	OutFeet = Hit.ImpactPoint + FVector(0, 0, 4);
	return true;
}

bool FRTSFormationPlanner::IsClear(UWorld& World, const FVector& Feet)
{
	return IsClear(World, Feet, FRTSFormationQuery());
}

bool FRTSFormationPlanner::IsClear(UWorld& World, const FVector& Feet, const FRTSFormationQuery& Query)
{
	return !BlockedByPoint(Query, Feet, Query.MoveMargin)
		&& !World.OverlapAnyTestByObjectType(ProbeCenter(Feet, Query, Query.MoveMargin), FQuat::Identity, StaticGeometry(), MoveBody(Query),
			FCollisionQueryParams(SCENE_QUERY_STAT(RTSClear), false));
}

bool FRTSFormationPlanner::CanStep(UWorld& World, const FVector& From, const FVector& To)
{
	return CanStep(World, From, To, FRTSFormationQuery());
}

bool FRTSFormationPlanner::CanStep(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery& Query)
{
	return FMath::Abs(From.Z - To.Z) <= Query.MaxStep && ClearSegment(World, From, To, Query) && IsClear(World, To, Query);
}

bool FRTSFormationPlanner::FindPath(UWorld& World, const FVector& From, const FVector& Goal, TArray<FVector>& OutPath)
{
	return FindPath(World, From, Goal, OutPath, FRTSFormationQuery(), nullptr);
}

bool FRTSFormationPlanner::FindPath(UWorld& World, const FVector& From, const FVector& Goal, TArray<FVector>& OutPath, const FRTSFormationQuery& Query, FRTSFormationPathStats* OutStats)
{
	if (OutStats)
	{
		*OutStats = FRTSFormationPathStats();
	}
	OutPath.Reset();
	if (FVector::Dist2D(From, Goal) > 32000.0 || !IsClear(World, Goal, Query))
	{
		return false;
	}
	if (ClearRoute(World, From, Goal, Query))
	{
		OutPath.Add(Goal);
		if (OutStats)
		{
			OutStats->bFound = true;
			OutStats->bDirectLine = true;
			OutStats->PathPoints = OutPath.Num();
		}
		return true;
	}

	// Sparse, start-relative A*: query only discovered cells, never rasterize the whole map.
	TMap<FIntPoint, FGridNode> Nodes;
	TArray<FOpenNode> Open;
	const FVector2D GoalCell((Goal.X - From.X) / Grid, (Goal.Y - From.Y) / Grid);
	FGridNode& Start = Nodes.Add(FIntPoint::ZeroValue);
	Start.Feet = From;
	Start.Cost = 0;
	Start.bWalkable = true;
	// Steering can leave the feet inside the planner's extra padding, but outside real collision.
	// Only the first grid edge may leave that padding using the normal movement sweep.
	const bool bNeedsEntry = !IsCellClear(World, From, Query) && IsClear(World, From, Query);
	Open.HeapPush(FOpenNode{FIntPoint::ZeroValue, FVector::Dist2D(From, Goal)});
	static const FIntPoint Neighbors[] = {{1,0}, {0,1}, {-1,0}, {0,-1}, {1,1}, {-1,1}, {-1,-1}, {1,-1}};
	int32 Expanded = 0;
	while (!Open.IsEmpty() && Expanded < SearchBudget)
	{
		FOpenNode Entry;
		Open.HeapPop(Entry, EAllowShrinking::No);
		FGridNode& Current = Nodes.FindChecked(Entry.Cell);
		if (Current.bClosed)
		{
			continue;
		}
		Current.bClosed = true;
		++Expanded;
		const FVector Feet = Current.Feet;
		const double Cost = Current.Cost;
		if (FVector::DistSquared2D(Feet, Goal) <= FMath::Square(Grid * 2.0) && ClearRoute(World, Feet, Goal, Query))
		{
			TArray<FVector> Reverse;
			Reverse.Add(Goal);
			for (FIntPoint Cell = Entry.Cell; Cell != FIntPoint::ZeroValue; Cell = Nodes.FindChecked(Cell).Parent)
			{
				Reverse.Add(Nodes.FindChecked(Cell).Feet);
			}
			// Bounded lookahead smooths grid corners without losing collision checks.
			FVector Anchor = From;
			for (int32 Index = Reverse.Num() - 1; Index >= 0;)
			{
				int32 Next = Index;
				for (int32 Candidate = FMath::Max(0, Index - 6); Candidate < Index; ++Candidate)
				{
					if (ClearRoute(World, Anchor, Reverse[Candidate], Query))
					{
						Next = Candidate;
						break;
					}
				}
				Anchor = OutPath.Emplace_GetRef(Reverse[Next]);
				Index = Next - 1;
			}
			if (OutStats)
			{
				OutStats->bFound = true;
				OutStats->bUsedAStar = true;
				OutStats->ExpandedNodes = Expanded;
				OutStats->PathPoints = OutPath.Num();
			}
			return true;
		}
		for (const FIntPoint& Offset : Neighbors)
		{
			const FIntPoint Cell = Entry.Cell + Offset;
			if (Cell.X < FMath::Min(0.0, GoalCell.X) - 24 || Cell.X > FMath::Max(0.0, GoalCell.X) + 24
				|| Cell.Y < FMath::Min(0.0, GoalCell.Y) - 24 || Cell.Y > FMath::Max(0.0, GoalCell.Y) + 24)
			{
				continue;
			}
			FGridNode* Node = Nodes.Find(Cell);
			if (!Node)
			{
				Node = &Nodes.Add(Cell);
				const FVector Approx = From + FVector(Cell.X * Grid, Cell.Y * Grid, 0);
				Node->bWalkable = ProjectGround(World, Approx, 48.0, Node->Feet) && IsCellClear(World, Node->Feet, Query);
			}
			const double CandidateCost = Cost + Grid * (Offset.X && Offset.Y ? UE_SQRT_2 : 1.0);
			if (!Node->bWalkable || Node->bClosed || CandidateCost >= Node->Cost
				|| FMath::Abs(Feet.Z - Node->Feet.Z) > Query.MaxStep)
			{
				continue;
			}
			// A 40 cm grid edge (57 cm diagonally) already has both endpoints ground-projected.
			const bool bCanEnter = bNeedsEntry && Entry.Cell == FIntPoint::ZeroValue;
			if (!(bCanEnter ? CanStep(World, Feet, Node->Feet, Query) : ClearRoute(World, Feet, Node->Feet, Query)))
			{
				continue;
			}
			Node->Cost = CandidateCost;
			Node->Parent = Entry.Cell;
			Open.HeapPush(FOpenNode{Cell, CandidateCost + FVector::Dist2D(Node->Feet, Goal)});
		}
	}
	if (OutStats)
	{
		OutStats->ExpandedNodes = Expanded;
	}
	return false;
}
