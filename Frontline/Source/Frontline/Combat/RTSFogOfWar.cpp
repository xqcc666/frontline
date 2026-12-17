#include "RTSFogOfWar.h"

#include "CollisionQueryParams.h"
#include "Engine/World.h"

FRTSFogConfig FRTSFogConfig::MakeTestCombatDefault()
{
	FRTSFogConfig Result;
	// Test_Combat ground bounds are x[-9200,9200], y[-7600,7600]; the grid adds a small margin and divides evenly.
	Result.CellSize = 120.0f;
	Result.WorldMinX = -9240.0f;
	Result.WorldMaxX = 9240.0f;
	Result.WorldMinY = -7620.0f;
	Result.WorldMaxY = 7620.0f;
	Result.VisionRange = 2600.0f;
	Result.UpdateInterval = 0.15f;
	Result.MemorySeconds = 6.0f;
	Result.ObstacleMinHeightCm = 100.0f;
	Result.WallSampleTopZ = 600.0f;
	Result.WallSampleBottomZ = -50.0f;
	return Result;
}

void FRTSFogOfWarState::Init(const FRTSFogConfig& InConfig)
{
	Config = InConfig;
	Config.CellSize = FMath::Max(1.0f, Config.CellSize);
	Config.VisionRange = FMath::Max(0.0f, Config.VisionRange);
	Config.UpdateInterval = FMath::Max(0.01f, Config.UpdateInterval);
	Config.MemorySeconds = FMath::Max(0.0f, Config.MemorySeconds);

	const int32 Width = FMath::Max(1, FMath::CeilToInt((Config.WorldMaxX - Config.WorldMinX) / Config.CellSize));
	const int32 Height = FMath::Max(1, FMath::CeilToInt((Config.WorldMaxY - Config.WorldMinY) / Config.CellSize));
	const int32 Total = Width * Height;
	GridInfo = FRTSFogGridInfo();
	GridInfo.CellSize = Config.CellSize;
	GridInfo.Width = Width;
	GridInfo.Height = Height;
	GridInfo.TotalCells = Total;
	GridInfo.WorldMinX = Config.WorldMinX;
	GridInfo.WorldMinY = Config.WorldMinY;
	GridInfo.WorldMaxX = Config.WorldMaxX;
	GridInfo.WorldMaxY = Config.WorldMaxY;
	GridInfo.VisionRange = Config.VisionRange;
	GridInfo.UpdateInterval = Config.UpdateInterval;
	GridInfo.MemorySeconds = Config.MemorySeconds;

	WallHeightCm.Init(0, Total);
	ObstacleCellCount = 0;
	for (int32 Side = 0; Side < 2; ++Side)
	{
		FRTSFogFactionState& FS = Factions[Side];
		FS.CurrentVisible.Init(0, Total);
		FS.Explored.Init(0, Total);
		FS.StateArray.Init(0, Total);
		FS.VisibleCellCount = 0;
		FS.ExploredCellCount = 0;
		FS.UnknownCellCount = Total;
		FS.Memory.Reset();
	}
	RefreshSerial = 0;
	LastRefreshTime = 0.0;
	bActive = true;
}

void FRTSFogOfWarState::Reset()
{
	Config = FRTSFogConfig();
	GridInfo = FRTSFogGridInfo();
	WallHeightCm.Reset();
	ObstacleCellCount = 0;
	for (int32 Side = 0; Side < 2; ++Side)
	{
		FRTSFogFactionState& FS = Factions[Side];
		FS.CurrentVisible.Reset();
		FS.Explored.Reset();
		FS.StateArray.Reset();
		FS.VisibleCellCount = 0;
		FS.ExploredCellCount = 0;
		FS.UnknownCellCount = 0;
		FS.Memory.Reset();
	}
	RefreshSerial = 0;
	LastRefreshTime = 0.0;
	bActive = false;
}

bool FRTSFogOfWarState::IsValidCell(int32 X, int32 Y) const
{
	return GridInfo.Width > 0 && GridInfo.Height > 0 && X >= 0 && X < GridInfo.Width && Y >= 0 && Y < GridInfo.Height;
}

int32 FRTSFogOfWarState::CellIndex(int32 X, int32 Y) const
{
	return IsValidCell(X, Y) ? (Y * GridInfo.Width + X) : INDEX_NONE;
}

void FRTSFogOfWarState::SetWallHeights(const TArray<uint16>& InHeights)
{
	WallHeightCm = InHeights;
	ObstacleCellCount = 0;
	for (int32 Index = 0; Index < WallHeightCm.Num(); ++Index)
	{
		if (static_cast<float>(WallHeightCm[Index]) >= Config.ObstacleMinHeightCm)
		{
			++ObstacleCellCount;
		}
	}
}

void FRTSFogOfWarState::SetWallHeight(int32 X, int32 Y, uint16 HeightCm)
{
	if (!IsValidCell(X, Y) || !WallHeightCm.IsValidIndex(CellIndex(X, Y)))
	{
		return;
	}
	WallHeightCm[CellIndex(X, Y)] = HeightCm;
}

uint16 FRTSFogOfWarState::GetWallHeightCm(int32 X, int32 Y) const
{
	const int32 Index = CellIndex(X, Y);
	return (Index != INDEX_NONE && WallHeightCm.IsValidIndex(Index)) ? WallHeightCm[Index] : static_cast<uint16>(0);
}

bool FRTSFogOfWarState::IsObstacleCell(int32 X, int32 Y) const
{
	return static_cast<float>(GetWallHeightCm(X, Y)) >= Config.ObstacleMinHeightCm;
}

FIntPoint FRTSFogOfWarState::WorldToCell(const FVector& WorldLocation) const
{
	if (GridInfo.Width <= 0 || GridInfo.Height <= 0 || Config.CellSize <= 0.0f)
	{
		return FIntPoint(-1, -1);
	}
	const int32 X = FMath::Clamp(FMath::FloorToInt((static_cast<float>(WorldLocation.X) - Config.WorldMinX) / Config.CellSize), 0, GridInfo.Width - 1);
	const int32 Y = FMath::Clamp(FMath::FloorToInt((static_cast<float>(WorldLocation.Y) - Config.WorldMinY) / Config.CellSize), 0, GridInfo.Height - 1);
	return FIntPoint(X, Y);
}

FVector FRTSFogOfWarState::GetCellCenter2D(int32 X, int32 Y) const
{
	const float CX = Config.WorldMinX + (static_cast<float>(X) + 0.5f) * Config.CellSize;
	const float CY = Config.WorldMinY + (static_cast<float>(Y) + 0.5f) * Config.CellSize;
	return FVector(CX, CY, 0.0);
}

bool FRTSFogOfWarState::HasGridLineOfSight(int32 StartX, int32 StartY, int32 EndX, int32 EndY) const
{
	if (!IsValidCell(StartX, StartY) || !IsValidCell(EndX, EndY))
	{
		return false;
	}
	if (StartX == EndX && StartY == EndY)
	{
		return true;
	}
	const int32 DX = EndX - StartX;
	const int32 DY = EndY - StartY;
	const int32 StepX = DX > 0 ? 1 : (DX < 0 ? -1 : 0);
	const int32 StepY = DY > 0 ? 1 : (DY < 0 ? -1 : 0);
	const double Inf = TNumericLimits<double>::Max();
	const double DeltaX = StepX != 0 ? FMath::Abs(1.0 / static_cast<double>(DX)) : Inf;
	const double DeltaY = StepY != 0 ? FMath::Abs(1.0 / static_cast<double>(DY)) : Inf;
	const double X = static_cast<double>(StartX) + 0.5;
	const double Y = static_cast<double>(StartY) + 0.5;
	double MaxX = Inf;
	double MaxY = Inf;
	if (StepX > 0)
	{
		MaxX = ((FMath::FloorToDouble(X) + 1.0) - X) / static_cast<double>(DX);
	}
	else if (StepX < 0)
	{
		MaxX = (X - FMath::FloorToDouble(X)) / static_cast<double>(-DX);
	}
	if (StepY > 0)
	{
		MaxY = ((FMath::FloorToDouble(Y) + 1.0) - Y) / static_cast<double>(DY);
	}
	else if (StepY < 0)
	{
		MaxY = (Y - FMath::FloorToDouble(Y)) / static_cast<double>(-DY);
	}

	int32 CX = StartX;
	int32 CY = StartY;
	int32 Guard = 0;
	const int32 MaxSteps = GridInfo.Width + GridInfo.Height + 8;
	while (CX != EndX || CY != EndY)
	{
		if (++Guard > MaxSteps)
		{
			return false;
		}
		if (MaxX < MaxY - 1e-9)
		{
			MaxX += DeltaX;
			CX += StepX;
		}
		else if (MaxY < MaxX - 1e-9)
		{
			MaxY += DeltaY;
			CY += StepY;
		}
		else
		{
			// Exact diagonal corner: conservatively reject if either side cell is blocked.
			const int32 NX = CX + StepX;
			const int32 NY = CY + StepY;
			if (NX == EndX && NY == EndY)
			{
				return true;
			}
			if (IsObstacleCell(NX, CY) || IsObstacleCell(CX, NY))
			{
				return false;
			}
			CX = NX;
			CY = NY;
			MaxX += DeltaX;
			MaxY += DeltaY;
		}
		if (CX == EndX && CY == EndY)
		{
			return true;
		}
		if (!IsValidCell(CX, CY) || IsObstacleCell(CX, CY))
		{
			return false;
		}
	}
	return true;
}

void FRTSFogOfWarState::RecomputeVisibility(const TArray<FRTSFogUnitSample>& Units)
{
	if (!bActive || GridInfo.TotalCells <= 0)
	{
		return;
	}
	const int32 Width = GridInfo.Width;
	const int32 Height = GridInfo.Height;
	const int32 Total = GridInfo.TotalCells;
	const double Range = static_cast<double>(Config.VisionRange);
	const double RangeSq = Range * Range;
	const float Cell = Config.CellSize;

	for (int32 Side = 0; Side < 2; ++Side)
	{
		FRTSFogFactionState& FS = Factions[Side];
		FMemory::Memzero(FS.CurrentVisible.GetData(), FS.CurrentVisible.Num() * sizeof(uint8));

		for (const FRTSFogUnitSample& Unit : Units)
		{
			if (!Unit.bAlive || static_cast<int32>(Unit.Side) != Side)
			{
				continue;
			}
			const FIntPoint UnitCell = WorldToCell(Unit.Location);
			const int32 OwnIndex = CellIndex(UnitCell.X, UnitCell.Y);
			if (OwnIndex != INDEX_NONE)
			{
				FS.CurrentVisible[OwnIndex] = 1;
				FS.Explored[OwnIndex] = 1;
			}
			const int32 MinX = FMath::Clamp(FMath::FloorToInt((static_cast<float>(Unit.Location.X) - Config.VisionRange - Config.WorldMinX) / Cell), 0, Width - 1);
			const int32 MaxX = FMath::Clamp(FMath::CeilToInt((static_cast<float>(Unit.Location.X) + Config.VisionRange - Config.WorldMinX) / Cell) - 1, 0, Width - 1);
			const int32 MinY = FMath::Clamp(FMath::FloorToInt((static_cast<float>(Unit.Location.Y) - Config.VisionRange - Config.WorldMinY) / Cell), 0, Height - 1);
			const int32 MaxY = FMath::Clamp(FMath::CeilToInt((static_cast<float>(Unit.Location.Y) + Config.VisionRange - Config.WorldMinY) / Cell) - 1, 0, Height - 1);
			for (int32 Y = MinY; Y <= MaxY; ++Y)
			{
				for (int32 X = MinX; X <= MaxX; ++X)
				{
					const int32 Index = Y * Width + X;
					if (FS.CurrentVisible[Index] != 0)
					{
						continue;
					}
					const FVector Center = GetCellCenter2D(X, Y);
					if (FVector::DistSquared2D(Center, Unit.Location) > RangeSq)
					{
						continue;
					}
					if (!HasGridLineOfSight(UnitCell.X, UnitCell.Y, X, Y))
					{
						continue;
					}
					FS.CurrentVisible[Index] = 1;
					FS.Explored[Index] = 1;
				}
			}
		}

		int32 VisibleCount = 0;
		int32 ExploredOnlyCount = 0;
		int32 UnknownCount = 0;
		for (int32 Index = 0; Index < Total; ++Index)
		{
			if (FS.CurrentVisible[Index] != 0)
			{
				FS.StateArray[Index] = static_cast<uint8>(ERTSFogCellState::Visible);
				++VisibleCount;
			}
			else if (FS.Explored[Index] != 0)
			{
				FS.StateArray[Index] = static_cast<uint8>(ERTSFogCellState::Explored);
				++ExploredOnlyCount;
			}
			else
			{
				FS.StateArray[Index] = static_cast<uint8>(ERTSFogCellState::Unknown);
				++UnknownCount;
			}
		}
		FS.VisibleCellCount = VisibleCount;
		FS.ExploredCellCount = ExploredOnlyCount;
		FS.UnknownCellCount = UnknownCount;
	}
}

void FRTSFogOfWarState::UpdateMemory(uint8 ViewerSide, const TArray<FRTSFogObservation>& VisibleObservations, double NowTime)
{
	if (!bActive || ViewerSide > 1)
	{
		return;
	}
	FRTSFogFactionState& FS = Factions[ViewerSide];
	for (TPair<FName, FRTSFogMemoryEntry>& Pair : FS.Memory)
	{
		Pair.Value.bCurrentlyVisible = false;
	}
	for (const FRTSFogObservation& Obs : VisibleObservations)
	{
		if (Obs.UnitKey.IsNone())
		{
			continue;
		}
		FRTSFogMemoryEntry& Entry = FS.Memory.FindOrAdd(Obs.UnitKey);
		Entry.UnitKey = Obs.UnitKey;
		Entry.GroupKey = Obs.GroupKey;
		Entry.LastSeenLocation = Obs.Location;
		Entry.LastSeenTime = static_cast<float>(NowTime);
		Entry.LastSeenAge = 0.0f;
		Entry.LastSeenCell = WorldToCell(Obs.Location);
		Entry.bCurrentlyVisible = true;
		Entry.bLastSeenCellLostVisibility = false;
	}

	TArray<FName> RemoveKeys;
	for (TPair<FName, FRTSFogMemoryEntry>& Pair : FS.Memory)
	{
		FRTSFogMemoryEntry& Entry = Pair.Value;
		if (Entry.bCurrentlyVisible)
		{
			continue;
		}
		const int32 CellIdx = CellIndex(Entry.LastSeenCell.X, Entry.LastSeenCell.Y);
		const bool bLastSeenCellVisible = CellIdx != INDEX_NONE && FS.CurrentVisible.IsValidIndex(CellIdx) && FS.CurrentVisible[CellIdx] != 0;
		if (!bLastSeenCellVisible)
		{
			// The spot is dark now: remember that it lost visibility. A cell still continuously visible at
			// the moment contact is lost must NOT clear the memory; coordinates stay frozen until expiry.
			Entry.bLastSeenCellLostVisibility = true;
		}
		else if (Entry.bLastSeenCellLostVisibility)
		{
			// The spot went dark earlier and is now re-observed with no unit there: confirmed empty.
			RemoveKeys.Add(Pair.Key);
			continue;
		}
		const double Age = NowTime - static_cast<double>(Entry.LastSeenTime);
		if (Age > static_cast<double>(Config.MemorySeconds))
		{
			RemoveKeys.Add(Pair.Key);
		}
		else
		{
			Entry.LastSeenAge = static_cast<float>(FMath::Max(0.0, Age));
		}
	}
	for (const FName& Key : RemoveKeys)
	{
		FS.Memory.Remove(Key);
	}
}

void FRTSFogOfWarState::NotifyVisibleDeath(uint8 ViewerSide, FName UnitKey)
{
	if (!bActive || ViewerSide > 1 || UnitKey.IsNone())
	{
		return;
	}
	Factions[ViewerSide].Memory.Remove(UnitKey);
}

int32 FRTSFogOfWarState::CollectMemory(uint8 ViewerSide, double NowTime, TArray<FRTSFogMemoryEntry>& OutEntries) const
{
	OutEntries.Reset();
	if (!bActive || ViewerSide > 1)
	{
		return 0;
	}
	const FRTSFogFactionState& FS = Factions[ViewerSide];
	for (const TPair<FName, FRTSFogMemoryEntry>& Pair : FS.Memory)
	{
		const FRTSFogMemoryEntry& Entry = Pair.Value;
		const double Age = NowTime - static_cast<double>(Entry.LastSeenTime);
		if (Age > static_cast<double>(Config.MemorySeconds))
		{
			continue;
		}
		if (!Entry.bCurrentlyVisible)
		{
			const int32 CellIdx = CellIndex(Entry.LastSeenCell.X, Entry.LastSeenCell.Y);
			const bool bLastSeenCellVisible = CellIdx != INDEX_NONE && FS.CurrentVisible.IsValidIndex(CellIdx) && FS.CurrentVisible[CellIdx] != 0;
			if (Entry.bLastSeenCellLostVisibility && bLastSeenCellVisible)
			{
				continue; // spot went dark, then was re-observed empty
			}
		}
		FRTSFogMemoryEntry Copy = Entry;
		Copy.LastSeenAge = static_cast<float>(FMath::Max(0.0, Age));
		OutEntries.Add(Copy);
	}
	OutEntries.Sort([](const FRTSFogMemoryEntry& A, const FRTSFogMemoryEntry& B)
	{
		return A.UnitKey.ToString() < B.UnitKey.ToString();
	});
	return OutEntries.Num();
}

ERTSFogCellState FRTSFogOfWarState::GetCellState(uint8 ViewerSide, int32 X, int32 Y) const
{
	if (!bActive || ViewerSide > 1)
	{
		return ERTSFogCellState::Unknown;
	}
	const int32 Index = CellIndex(X, Y);
	if (Index == INDEX_NONE || !Factions[ViewerSide].StateArray.IsValidIndex(Index))
	{
		return ERTSFogCellState::Unknown;
	}
	return static_cast<ERTSFogCellState>(Factions[ViewerSide].StateArray[Index]);
}

const FRTSFogFactionState& FRTSFogOfWarState::GetFactionState(uint8 ViewerSide) const
{
	static const FRTSFogFactionState EmptyState;
	return ViewerSide <= 1 ? Factions[ViewerSide] : EmptyState;
}

void BuildFogWallMaskFromWorld(UWorld* World, FRTSFogOfWarState& State)
{
	if (!World || !State.IsActive())
	{
		return;
	}
	const FRTSFogGridInfo& Info = State.GetGridInfo();
	const FRTSFogConfig& Config = State.GetConfig();
	TArray<uint16> Heights;
	Heights.SetNumZeroed(Info.TotalCells);
	FCollisionQueryParams Params(SCENE_QUERY_STAT(RTSFogWallMask), false);
	const float TopZ = Config.WallSampleTopZ;
	const float BottomZ = Config.WallSampleBottomZ;
	FCollisionObjectQueryParams ObjectParams(ECC_WorldStatic);
	for (int32 Y = 0; Y < Info.Height; ++Y)
	{
		for (int32 X = 0; X < Info.Width; ++X)
		{
			const FVector Center = State.GetCellCenter2D(X, Y);
			FHitResult Hit;
			if (World->LineTraceSingleByObjectType(Hit, FVector(Center.X, Center.Y, TopZ), FVector(Center.X, Center.Y, BottomZ), ObjectParams, Params))
			{
				const float Height = FMath::Clamp(Hit.ImpactPoint.Z, 0.0f, 65535.0f);
				Heights[Y * Info.Width + X] = static_cast<uint16>(FMath::RoundToInt(Height));
			}
		}
	}
	State.SetWallHeights(Heights);
}
