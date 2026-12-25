#pragma once

#include "CoreMinimal.h"
#include "Templates/Function.h"

class UWorld;

enum class ERTSFormation : uint8 { Compact, Line, Column, Loose };

/** Optional per-request planner configuration. Defaults preserve the original 130 cm planner. */
struct FRTSFormationQuery
{
	double Radius = 130.0;
	double MoveMargin = 10.0;
	double PathMargin = 35.0;
	double CellSafety = 10.0;
	double MaxStep = 32.0;
	double Clearance = 36.0;
	double HalfHeight = 140.0;
	// Optional rotated rectangle obstacle in XY: yaw degrees, half extents along forward/right.
	bool bUseObstacleRect = false;
	FVector ObstacleCenter = FVector::ZeroVector;
	double ObstacleYawDegrees = 0.0;
	double ObstacleHalfLength = 196.0;
	double ObstacleHalfWidth = 147.0;
	// Optional synchronous dynamic obstacle check: returns true when blocked; ActualRadius includes margin.
	TFunction<bool(const FVector& From, const FVector& To, double ActualRadius)> DynamicObstacleTest;
};

/** Per-request planner diagnostics. */
struct FRTSFormationPathStats
{
	bool bFound = false;
	bool bDirectLine = false;
	bool bUsedAStar = false;
	int32 ExpandedNodes = 0;
	int32 PathPoints = 0;
};

/** Grounded, single-layer planner for the greybox. Distances are in cm. */
struct FRONTLINE_API FRTSFormationPlanner
{
	static constexpr double Radius = 130.0;
	static constexpr double Spacing = 390.0;
	static constexpr double MaxStep = 32.0;

	static TArray<FVector> MakeSlots(ERTSFormation Formation, int32 Count, const FVector& Center, const FVector& Forward);
	static bool ProjectGround(UWorld& World, const FVector& Near, double VerticalRange, FVector& OutFeet);
	static bool IsClear(UWorld& World, const FVector& Feet);
	static bool CanStep(UWorld& World, const FVector& From, const FVector& To);
	// Returns feet-space waypoints, excluding From; budget is per request, never per movement tick.
	static bool FindPath(UWorld& World, const FVector& From, const FVector& Goal, TArray<FVector>& OutPath);
	static bool IsClear(UWorld& World, const FVector& Feet, const FRTSFormationQuery& Query);
	static bool CanStep(UWorld& World, const FVector& From, const FVector& To, const FRTSFormationQuery& Query);
	static bool FindPath(UWorld& World, const FVector& From, const FVector& Goal, TArray<FVector>& OutPath, const FRTSFormationQuery& Query, FRTSFormationPathStats* OutStats = nullptr);
};
