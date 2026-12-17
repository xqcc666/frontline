#pragma once

#include "CoreMinimal.h"

class UWorld;

/** Three-state fog cell state for one faction. No reflection types in this file. */
enum class ERTSFogCellState : uint8
{
	Unknown = 0,
	Explored = 1,
	Visible = 2
};

/** Plain tuning/config for the fog grid (one instantiated per match as a subsystem member). */
struct FRTSFogConfig
{
	float CellSize = 120.0f;
	float WorldMinX = -9240.0f;
	float WorldMaxX = 9240.0f;
	float WorldMinY = -7620.0f;
	float WorldMaxY = 7620.0f;
	float VisionRange = 2600.0f;
	float UpdateInterval = 0.15f;
	float MemorySeconds = 6.0f;
	float ObstacleMinHeightCm = 100.0f;
	float WallSampleTopZ = 600.0f;
	float WallSampleBottomZ = -50.0f;

	static FRTSFogConfig MakeTestCombatDefault();
};

/** Read-only grid metadata for HUD/presentation. */
struct FRTSFogGridInfo
{
	float CellSize = 0.0f;
	int32 Width = 0;
	int32 Height = 0;
	int32 TotalCells = 0;
	float WorldMinX = 0.0f;
	float WorldMinY = 0.0f;
	float WorldMaxX = 0.0f;
	float WorldMaxY = 0.0f;
	float VisionRange = 0.0f;
	float UpdateInterval = 0.0f;
	float MemorySeconds = 0.0f;
};

/** Unit position sample fed to the grid visibility pass. Side: 0 Friendly, 1 Enemy. */
struct FRTSFogUnitSample
{
	FName UnitKey;
	FName GroupKey;
	uint8 Side = 0;
	FVector Location = FVector::ZeroVector;
	bool bAlive = true;
};

/** Opponent observation (visible this refresh) fed to the last-seen memory. */
struct FRTSFogObservation
{
	FName UnitKey;
	FName GroupKey;
	FVector Location = FVector::ZeroVector;
};

/** Read-only last-seen memory entry. Carries last seen coordinates/time, never live state of unseen units. */
struct FRTSFogMemoryEntry
{
	FName UnitKey;
	FName GroupKey;
	FVector LastSeenLocation = FVector::ZeroVector;
	float LastSeenTime = 0.0f;
	float LastSeenAge = 0.0f;
	FIntPoint LastSeenCell = FIntPoint(0, 0);
	bool bCurrentlyVisible = false;
	// True after the last-seen cell has been observed non-visible following contact loss;
	// only re-observing that cell empty then clears the entry.
	bool bLastSeenCellLostVisibility = false;
};

/** Read-only currently visible enemy entry. */
struct FRTSFogVisibleUnit
{
	FName UnitKey;
	FName GroupKey;
	FVector Location = FVector::ZeroVector;
	float Distance = 0.0f;
};

/** Per-faction fog arrays and memory. */
struct FRTSFogFactionState
{
	TArray<uint8> CurrentVisible;
	TArray<uint8> Explored;
	TArray<uint8> StateArray; // 0 Unknown, 1 Explored, 2 Visible
	int32 VisibleCellCount = 0;
	int32 ExploredCellCount = 0; // ever-seen cells not currently visible
	int32 UnknownCellCount = 0;
	TMap<FName, FRTSFogMemoryEntry> Memory;
};

/**
 * Pure C++ fog of war data/algorithm holder.
 * Owned per match by the combat simulation; no static state, no replication, no reflected types.
 */
class FRTSFogOfWarState
{
public:
	void Init(const FRTSFogConfig& InConfig);
	void Reset();
	bool IsActive() const { return bActive; }
	const FRTSFogConfig& GetConfig() const { return Config; }
	const FRTSFogGridInfo& GetGridInfo() const { return GridInfo; }
	uint32 GetRefreshSerial() const { return RefreshSerial; }
	double GetLastRefreshTime() const { return LastRefreshTime; }
	void CommitRefresh(double NowSeconds) { ++RefreshSerial; LastRefreshTime = NowSeconds; }

	void SetWallHeights(const TArray<uint16>& InHeights);
	void SetWallHeight(int32 X, int32 Y, uint16 HeightCm);
	int32 GetObstacleCellCount() const { return ObstacleCellCount; }
	bool IsValidCell(int32 X, int32 Y) const;
	int32 CellIndex(int32 X, int32 Y) const;
	FIntPoint WorldToCell(const FVector& WorldLocation) const;
	FVector GetCellCenter2D(int32 X, int32 Y) const;
	uint16 GetWallHeightCm(int32 X, int32 Y) const;
	bool IsObstacleCell(int32 X, int32 Y) const;

	/** Grid DDA against the static wall height mask; no world traces. */
	bool HasGridLineOfSight(int32 StartX, int32 StartY, int32 EndX, int32 EndY) const;

	/** Low-frequency grid visibility pass for both factions using alive unit samples. */
	void RecomputeVisibility(const TArray<FRTSFogUnitSample>& Units);

	/**
	 * Updates one faction's last-seen memory from currently visible opponents.
	 * Lost contact freezes last-seen coordinates until re-seen, re-patrolled empty after the cell went dark, or MemorySeconds expires.
	 */
	void UpdateMemory(uint8 ViewerSide, const TArray<FRTSFogObservation>& VisibleObservations, double NowTime);

	/** Clears a memory entry from a real visible-death event (never called for unseen deaths). */
	void NotifyVisibleDeath(uint8 ViewerSide, FName UnitKey);

	/** Read-only memory collection filtered by current time and the same re-patrol/expiry rules (no mutation). */
	int32 CollectMemory(uint8 ViewerSide, double NowTime, TArray<FRTSFogMemoryEntry>& OutEntries) const;

	ERTSFogCellState GetCellState(uint8 ViewerSide, int32 X, int32 Y) const;
	const FRTSFogFactionState& GetFactionState(uint8 ViewerSide) const;
	const TArray<uint16>& GetWallHeightArray() const { return WallHeightCm; }

private:
	FRTSFogConfig Config;
	FRTSFogGridInfo GridInfo;
	bool bActive = false;
	uint32 RefreshSerial = 0;
	double LastRefreshTime = 0.0;
	TArray<uint16> WallHeightCm;
	int32 ObstacleCellCount = 0;
	FRTSFogFactionState Factions[2];
};

/** Builds the static wall height mask using one vertical WorldStatic trace per cell (scenario start only). */
void BuildFogWallMaskFromWorld(UWorld* World, FRTSFogOfWarState& State);
