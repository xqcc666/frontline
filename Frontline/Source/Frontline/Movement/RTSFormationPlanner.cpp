#include "RTSFormationPlanner.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"

namespace
{
	constexpr double Grid = 40.0;
	constexpr double Clearance = 36.0; // Ignore road paint, thin platforms and low trim.
	constexpr double HalfHeight = 140.0;
	constexpr double MoveMargin = 10.0; // Actual members are 132 cm capsules; keep a sweep margin.
	constexpr double PathMargin = 35.0; // Planned paths keep wider clearance than member movement.
	constexpr double CellSafety = 10.0; // Extra gap required at A* cells beyond the planned path body.
	constexpr int32 SearchBudget = 12000;

	const FCollisionObjectQueryParams& StaticGeometry()
	{
		static const FCollisionObjectQueryParams Objects(ECC_WorldStatic);
		return Objects;
	}

	double ShapeHalfHeight(double Margin)
	{
		const double ShapeRadius = FRTSFormationPlanner::Radius + Margin;
		return FMath::Max(HalfHeight, ShapeRadius);
	}

	FVector ProbeCenter(const FVector& Feet, double Margin)
	{
		return Feet + FVector(0, 0, Clearance + ShapeHalfHeight(Margin));
	}

	FCollisionShape CapsuleFor(double Margin)
	{
		return FCollisionShape::MakeCapsule(FRTSFormationPlanner::Radius + Margin, ShapeHalfHeight(Margin));
	}

	FCollisionShape MoveBody() { return CapsuleFor(MoveMargin); }
	FCollisionShape PathBody() { return CapsuleFor(PathMargin); }

	bool IsCellClear(UWorld& World, const FVector& Feet)
	{
		const double Margin = PathMargin + CellSafety;
		return !World.OverlapAnyTestByObjectType(ProbeCenter(Feet, Margin), FQuat::Identity, StaticGeometry(), CapsuleFor(Margin),
			FCollisionQueryParams(SCENE_QUERY_STAT(RTSCell), false));
	}

	bool SweepWith(UWorld& World, const FVector& From, const FVector& To, double Margin, const FCollisionShape& Shape)
	{
		FVector A = ProbeCenter(From, Margin), B = ProbeCenter(To, Margin);
		// Do not sweep the lower lip into the walkable step that was just projected.
		A.Z = B.Z = FMath::Max(A.Z, B.Z);
		return !World.SweepTestByObjectType(A, B, FQuat::Identity, StaticGeometry(), Shape,
			FCollisionQueryParams(SCENE_QUERY_STAT(RTSBody), false));
	}

	bool ClearSegment(UWorld& World, const FVector& From, const FVector& To)
	{
		return SweepWith(World, From, To, MoveMargin, MoveBody());
	}

	bool ClearPathSegment(UWorld& World, const FVector& From, const FVector& To)
	{
		return SweepWith(World, From, To, PathMargin, PathBody());
	}

	bool ClearRoute(UWorld& World, const FVector& From, const FVector& To)
	{
		const double Distance = FVector::Dist2D(From, To);
		if (Distance > 32000.0 || !ClearPathSegment(World, From, To))
		{
			return false;
		}
		const int32 Steps = FMath::Max(1, FMath::CeilToInt(Distance / 120.0));
		FVector Previous = From;
		for (int32 I = 1; I <= Steps; ++I)
		{
			FVector Next = FMath::Lerp(From, To, static_cast<double>(I) / Steps);
			Next.Z = Previous.Z;
			if (!FRTSFormationPlanner::ProjectGround(World, Next, FRTSFormationPlanner::MaxStep, Next))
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
	return !World.OverlapAnyTestByObjectType(ProbeCenter(Feet, MoveMargin), FQuat::Identity, StaticGeometry(), MoveBody(),
		FCollisionQueryParams(SCENE_QUERY_STAT(RTSClear), false));
}

bool FRTSFormationPlanner::CanStep(UWorld& World, const FVector& From, const FVector& To)
{
	return FMath::Abs(From.Z - To.Z) <= MaxStep && ClearSegment(World, From, To) && IsClear(World, To);
}

bool FRTSFormationPlanner::FindPath(UWorld& World, const FVector& From, const FVector& Goal, TArray<FVector>& OutPath)
{
	OutPath.Reset();
	if (FVector::Dist2D(From, Goal) > 32000.0 || !IsClear(World, Goal))
	{
		return false;
	}
	if (ClearRoute(World, From, Goal))
	{
		OutPath.Add(Goal);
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
	const bool bNeedsEntry = !IsCellClear(World, From) && IsClear(World, From);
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
		if (FVector::DistSquared2D(Feet, Goal) <= FMath::Square(Grid * 2.0) && ClearRoute(World, Feet, Goal))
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
					if (ClearRoute(World, Anchor, Reverse[Candidate]))
					{
						Next = Candidate;
						break;
					}
				}
				Anchor = OutPath.Emplace_GetRef(Reverse[Next]);
				Index = Next - 1;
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
				Node->bWalkable = ProjectGround(World, Approx, 48.0, Node->Feet) && IsCellClear(World, Node->Feet);
			}
			const double CandidateCost = Cost + Grid * (Offset.X && Offset.Y ? UE_SQRT_2 : 1.0);
			if (!Node->bWalkable || Node->bClosed || CandidateCost >= Node->Cost
				|| FMath::Abs(Feet.Z - Node->Feet.Z) > MaxStep)
			{
				continue;
			}
			// A 40 cm grid edge (57 cm diagonally) already has both endpoints ground-projected.
			const bool bCanEnter = bNeedsEntry && Entry.Cell == FIntPoint::ZeroValue;
			if (!(bCanEnter ? CanStep(World, Feet, Node->Feet) : ClearRoute(World, Feet, Node->Feet)))
			{
				continue;
			}
			Node->Cost = CandidateCost;
			Node->Parent = Entry.Cell;
			Open.HeapPush(FOpenNode{Cell, CandidateCost + FVector::Dist2D(Node->Feet, Goal)});
		}
	}
	return false;
}
