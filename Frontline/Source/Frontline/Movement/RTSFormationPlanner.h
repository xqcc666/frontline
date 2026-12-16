#pragma once

#include "CoreMinimal.h"

class UWorld;

enum class ERTSFormation : uint8 { Compact, Line, Column, Loose };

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
};
