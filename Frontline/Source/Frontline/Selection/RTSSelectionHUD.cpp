#include "RTSSelectionHUD.h"

#include "Engine/Engine.h"
#include "Engine/World.h"
#include "Camera/PlayerCameraManager.h"
#include "GameFramework/HUD.h"
#include "GameFramework/PlayerController.h"
#include "CanvasItem.h"
#include "Engine/Canvas.h"
#include "Engine/Texture2D.h"
#include "TextureResource.h"
#include "HAL/IConsoleManager.h"
#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
#include "Kismet/KismetSystemLibrary.h"
#endif
#include "../Squads/RTSSquadMovementSubsystem.h"

namespace
{
	const FLinearColor Mint(0.28f, 1.0f, 0.72f);
	const FLinearColor Ink(0.015f, 0.032f, 0.048f, 0.94f);
	const FLinearColor CombatBlue(0.04f, 0.43f, 1.0f);
	const FLinearColor CombatCyan(0.03f, 0.88f, 0.95f);
	const FLinearColor CombatRed(1.0f, 0.10f, 0.06f);
	const FLinearColor CombatAmber(1.0f, 0.66f, 0.18f);

	FLinearColor CombatGroupColor(FName GroupKey, ERTSCombatFaction Faction)
	{
		const FString Key = GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1"))) { return CombatBlue; }
		if (Key.EndsWith(TEXT("G3"))) { return CombatCyan; }
		if (Key.EndsWith(TEXT("G2"))) { return CombatRed; }
		if (Key.EndsWith(TEXT("G4"))) { return FLinearColor(1.0f, 0.76f, 0.34f, 1.0f); }
		if (Key.EndsWith(TEXT("G5"))) { return CombatBlue; }
		if (Key.EndsWith(TEXT("G6"))) { return FLinearColor(0.03f, 0.36f, 0.95f, 1.0f); }
		if (Key.EndsWith(TEXT("G7"))) { return CombatRed; }
		return Faction == ERTSCombatFaction::Enemy ? CombatRed : CombatCyan;
	}

	bool IsP8VehicleGroupKey(FName GroupKey)
	{
		const FString Key = GroupKey.ToString();
		return Key.EndsWith(TEXT("G6")) || Key.EndsWith(TEXT("G7"));
	}

	const FRTSCombatUnitSnapshot* FindCombatUnit(const FRTSCombatSnapshot& Snapshot, FName Key)
	{
		if (Key.IsNone())
		{
			return nullptr;
		}
		for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
		{
			if (Unit.UnitKey == Key)
			{
				return &Unit;
			}
		}
		return nullptr;
	}

	FString ShortCombatKey(FName Key)
	{
		FString Text = Key.ToString();
		Text.RemoveFromStart(TEXT("P02_Combat_"));
		Text.RemoveFromStart(TEXT("P02_"));
		return Text;
	}

	// ---------- P5 fog-of-war presentation (read-only over simulation API) ----------
	struct FHudFogInfo
	{
		const URTSCombatSimulation* Simulation = nullptr;
		bool bActive = false;
		TArray<FRTSFogVisibleUnit> VisibleEnemies;
		TSet<FName> VisibleEnemyKeys;
		TArray<FRTSFogMemoryEntry> Memory;
		TMap<FName, int32> VisibleByGroup;
		TMap<FName, int32> LostByGroup;
		int32 VisibleEnemyCount = 0;
		int32 LostEnemyCount = 0;
	};

	struct FHudFogFrameCache
	{
		const UWorld* World = nullptr;
		uint64 Frame = MAX_uint64;
		uint32 RefreshSerial = MAX_uint32;
		FHudFogInfo Info;
	};
	FHudFogFrameCache GHudFogFrameCache;

	const FHudFogInfo& GetHudFogInfo(const APlayerController* Player)
	{
		static FHudFogInfo EmptyInfo;
		if (!Player)
		{
			return EmptyInfo;
		}
		const UWorld* World = Player->GetWorld();
		const URTSCombatSimulation* Sim = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		const uint64 Frame = GFrameCounter;
		if (!Sim || !Sim->IsFogOfWarActive())
		{
			if (GHudFogFrameCache.World != World || GHudFogFrameCache.Frame != Frame)
			{
				GHudFogFrameCache = FHudFogFrameCache();
				GHudFogFrameCache.World = World;
				GHudFogFrameCache.Frame = Frame;
				GHudFogFrameCache.Info.Simulation = Sim;
			}
			return GHudFogFrameCache.Info;
		}
		if (GHudFogFrameCache.World != World || GHudFogFrameCache.Frame != Frame)
		{
			if (GHudFogFrameCache.World != World || GHudFogFrameCache.Info.Simulation != Sim)
			{
				GHudFogFrameCache.Info = FHudFogInfo();
				GHudFogFrameCache.RefreshSerial = MAX_uint32;
			}
			GHudFogFrameCache.World = World;
			GHudFogFrameCache.Frame = Frame;
			FHudFogInfo& Info = GHudFogFrameCache.Info;
			Info.Simulation = Sim;
			Info.bActive = true;
			// Only terrain is throttled. Resolve contacts once per rendered frame.
			{
				Info.VisibleEnemies.Reset();
				Sim->GetFogVisibleEnemies(ERTSCombatFaction::Friendly, Info.VisibleEnemies);
				Info.VisibleEnemyKeys.Reset();
				Info.VisibleByGroup.Reset();
				for (const FRTSFogVisibleUnit& Enemy : Info.VisibleEnemies)
				{
					Info.VisibleEnemyKeys.Add(Enemy.UnitKey);
					++Info.VisibleByGroup.FindOrAdd(Enemy.GroupKey);
				}
				Info.VisibleEnemyCount = Info.VisibleEnemies.Num();
			}
			Info.Memory.Reset();
			Sim->GetFogMemoryList(ERTSCombatFaction::Friendly, Info.Memory);
			Info.LostByGroup.Reset();
			int32 LostCount = 0;
			for (const FRTSFogMemoryEntry& Entry : Info.Memory)
			{
				if (Entry.bCurrentlyVisible)
				{
					continue;
				}
				++LostCount;
				++Info.LostByGroup.FindOrAdd(Entry.GroupKey);
			}
			Info.LostEnemyCount = LostCount;
			Info.VisibleEnemyCount = Info.VisibleEnemies.Num();
		}
		return GHudFogFrameCache.Info;
	}

	int32 FogGroupCount(const TMap<FName, int32>& Counts, const TCHAR* Suffix)
	{
		int32 Total = 0;
		for (const TPair<FName, int32>& Pair : Counts)
		{
			if (Pair.Key.ToString().EndsWith(Suffix))
			{
				Total += Pair.Value;
			}
		}
		return Total;
	}

	bool IsHudUnitVisible(const FHudFogInfo& Fog, const FRTSCombatUnitSnapshot& Unit)
	{
		if (!Fog.bActive)
		{
			return true;
		}
		if (Unit.Faction != ERTSCombatFaction::Enemy)
		{
			return true;
		}
		return Fog.VisibleEnemyKeys.Contains(Unit.UnitKey);
	}

	bool IsHudUnitKeyVisible(const FHudFogInfo& Fog, const FRTSCombatSnapshot& Snapshot, FName Key, bool bDeadLocationCounts)
	{
		if (!Fog.bActive || Key.IsNone())
		{
			return true;
		}
		const FRTSCombatUnitSnapshot* Unit = FindCombatUnit(Snapshot, Key);
		if (!Unit)
		{
			return false;
		}
		if (Unit->Faction != ERTSCombatFaction::Enemy)
		{
			return true;
		}
		if (Fog.VisibleEnemyKeys.Contains(Key))
		{
			return true;
		}
		if (bDeadLocationCounts && Fog.Simulation)
		{
			FIntPoint Cell(0, 0);
			if (Fog.Simulation->WorldToFogCell(Unit->Location, Cell))
			{
				return Fog.Simulation->GetFogCellState(ERTSCombatFaction::Friendly, Cell.X, Cell.Y) == ERTSFogCellState::Visible;
			}
		}
		return false;
	}

	bool IsHudEventVisible(const FHudFogInfo& Fog, const FRTSCombatSnapshot& Snapshot, const FRTSCombatEvent& Event)
	{
		if (!Fog.bActive)
		{
			return true;
		}
		switch (Event.Type)
		{
		case ERTSCombatEventType::FirePulse:
			return IsHudUnitKeyVisible(Fog, Snapshot, Event.SourceKey, false) && IsHudUnitKeyVisible(Fog, Snapshot, Event.TargetKey, false);
		case ERTSCombatEventType::DamageApplied:
			return IsHudUnitKeyVisible(Fog, Snapshot, Event.TargetKey, true)
				&& (Event.SourceKey.IsNone() || IsHudUnitKeyVisible(Fog, Snapshot, Event.SourceKey, true));
		case ERTSCombatEventType::UnitDestroyed:
			return IsHudUnitKeyVisible(Fog, Snapshot, Event.SourceKey, true);
		case ERTSCombatEventType::EnergyDepleted:
		case ERTSCombatEventType::EnergyRecovered:
			return IsHudUnitKeyVisible(Fog, Snapshot, Event.SourceKey, false);
		default:
			return true;
		}
	}

	const FLinearColor FogVisibleColor(0.010f, 0.030f, 0.070f, 0.0f);
	const FLinearColor FogExploredColor(0.018f, 0.055f, 0.135f, 0.56f);
	const FLinearColor FogUnknownColor(0.004f, 0.010f, 0.026f, 0.93f);

	FLinearColor FogStateColor(uint8 State)
	{
		if (State == static_cast<uint8>(ERTSFogCellState::Visible))
		{
			return FogVisibleColor;
		}
		if (State == static_cast<uint8>(ERTSFogCellState::Explored))
		{
			return FogExploredColor;
		}
		return FogUnknownColor;
	}

	struct FFogLayerCache
	{
		const UWorld* World = nullptr;
		const URTSCombatSimulation* Simulation = nullptr;
		uint32 RefreshSerial = MAX_uint32;
		int32 Width = 0;
		int32 Height = 0;
		float CellSize = 0.0f;
		float MinX = 0.0f;
		float MinY = 0.0f;
		TArray<uint8> States;
		TArray<FLinearColor> CellColors;
		TArray<FLinearColor> CornerColors;
	};
	FFogLayerCache GFogLayerCache;
	// One run per contiguous strip of known terrain. No unknown obstacle data is drawn.
	struct FMapStrip { int32 X, EndX, Y; uint8 Shade; };
	TArray<FMapStrip> GMapStrips;
	uint64 GQueueFrame = MAX_uint64;
	float GQueueBottom = 0.f;
	FBox2D GQueuePanelRect = FBox2D(ForceInit);
	FBox2D GCommandPanelRect = FBox2D(ForceInit);
	FBox2D GSupplyPanelRect = FBox2D(ForceInit);

	// Single-player: keep only the last presented geometry, never unit data.
	struct FTacticalMapLayout
	{
		TWeakObjectPtr<APlayerController> Owner;
		uint64 Frame = 0;
		FIntPoint Viewport = FIntPoint::ZeroValue;
		FBox2D Panel = FBox2D(ForceInit);
		FBox2D Body = FBox2D(ForceInit);
		FVector2D WorldMax = FVector2D::ZeroVector;
		double UnitsPerPixel = 1.0;
		float Scale = 0.75f;
		float Margin = 6.0f;
		float Header = 19.5f;
		float Pixel = 0.0f;
		float QueueBottom = 0.0f;
		float BottomLimit = 0.0f;
		bool bValid = false;

		FVector2D Project(const FVector& P) const
		{
			return Body.Min + (WorldMax - FVector2D(P.X, P.Y)) / UnitsPerPixel;
		}
	};
	FTacticalMapLayout GMapLayout;

	float TacticalMapScaleForHeight(int32 Height)
	{
		return FMath::Clamp(Height / 900.0f, 0.75f, 1.6f);
	}

	// Reserve vertical room below the top-right queue for the map and the bottom status panel drawn after it.
	float TacticalMapQueueReserve(int32 Height)
	{
		return 340.0f * TacticalMapScaleForHeight(Height);
	}

	// Shared pure layout: used by the HUD draw, input hit test and the dev probe.
	bool ComputeTacticalMapLayout(const FRTSFogGridInfo& Grid, int32 Width, int32 Height, float Bottom, float QueueBottom, bool bQueueDrawn, FTacticalMapLayout& OutLayout)
	{
		OutLayout = FTacticalMapLayout();
		if (Grid.Width <= 0 || Grid.Height <= 0 || Grid.CellSize <= 0.0f || Width <= 0 || Height <= 0)
		{
			return false;
		}
		const float S = TacticalMapScaleForHeight(Height);
		const float Top = FMath::Max(0.15f * Height, bQueueDrawn ? QueueBottom + 9.0f * S : 0.0f);
		const float Margin = 8.0f * S;
		const float Header = 26.0f * S;
		const float Pixel = FMath::Min3(Width * 0.185f / Grid.Width, 234.0f * S / Grid.Width, (Bottom - Top - Header - 3.0f * Margin) / Grid.Height);
		if (Pixel <= 0.0f || Pixel * Grid.Width < 90.0f * S)
		{
			return false;
		}
		const float MapW = Pixel * Grid.Width;
		const float MapH = Pixel * Grid.Height;
		const float MinY = Top + Header;
		const float MaxY = Bottom - MapH - 2.0f * Margin;
		if (MaxY < MinY - 0.01f)
		{
			return false;
		}
		const float X = Width - MapW - Margin - 18.0f * S;
		const float Y = FMath::Clamp(0.49f * Height - MapH * 0.5f, MinY, FMath::Max(MinY, MaxY));
		// The map is drawn before the bottom-right status panel; never overlap that later panel.
		if (X < 0.0f || Y < 0.0f || X + MapW > Width || Y + MapH + Margin > Bottom + 0.01f)
		{
			return false;
		}
		OutLayout.Viewport = FIntPoint(Width, Height);
		OutLayout.Panel = FBox2D(FVector2D(X - Margin, Y - Header), FVector2D(X + MapW + Margin, Y + MapH + Margin));
		OutLayout.Body = FBox2D(FVector2D(X, Y), FVector2D(X + MapW, Y + MapH));
		OutLayout.WorldMax = FVector2D(Grid.WorldMaxX, Grid.WorldMaxY);
		OutLayout.UnitsPerPixel = double(Grid.CellSize) / Pixel;
		OutLayout.Scale = S;
		OutLayout.Margin = Margin;
		OutLayout.Header = Header;
		OutLayout.Pixel = Pixel;
		OutLayout.QueueBottom = QueueBottom;
		OutLayout.BottomLimit = Bottom;
		OutLayout.bValid = true;
		return true;
	}

	// Shared pure hit test: frame/title checks viewport freshness and body membership; only body maps world.
	RTSSelectionHUD::EMapHit HitTacticalMapLayout(const FTacticalMapLayout& Layout, const FIntPoint& CurrentViewport, const FVector2D& Cursor, FVector2D* OutWorld = nullptr)
	{
		if (!Layout.bValid || !Layout.Panel.IsInsideOrOn(Cursor))
		{
			return RTSSelectionHUD::EMapHit::Outside;
		}
		if (Layout.Viewport != CurrentViewport || !Layout.Body.IsInsideOrOn(Cursor))
		{
			return RTSSelectionHUD::EMapHit::Frame;
		}
		if (OutWorld)
		{
			*OutWorld = Layout.WorldMax - (Cursor - Layout.Body.Min) * Layout.UnitsPerPixel;
		}
		return RTSSelectionHUD::EMapHit::Ground;
	}

	void RebuildFogLayerCache(const URTSCombatSimulation& Sim)
	{
		const FRTSFogGridInfo& Info = Sim.GetFogGridInfo();
		FFogLayerCache& Cache = GFogLayerCache;
		Cache.World = Sim.GetWorld();
		Cache.Simulation = &Sim;
		Cache.RefreshSerial = Sim.GetFogRefreshSerial();
		Cache.Width = Info.Width;
		Cache.Height = Info.Height;
		Cache.CellSize = Info.CellSize;
		Cache.MinX = Info.WorldMinX;
		Cache.MinY = Info.WorldMinY;
		Cache.States = Sim.GetFogCellStateArray(ERTSCombatFaction::Friendly);
		const int32 W = Info.Width;
		const int32 H = Info.Height;
		GMapStrips.Reset();
		const TArray<uint16>& Walls = Sim.GetFogWallHeightArray();
		auto ShadeAt = [&](int32 I) -> uint8
		{
			if (!Cache.States.IsValidIndex(I) || Cache.States[I] == 0) { return 0; }
			return Walls.IsValidIndex(I) && Walls[I] > 0 ? 3 : Cache.States[I];
		};
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; )
			{
				const int32 First = X;
				const uint8 Shade = ShadeAt(Y * W + X++);
				while (X < W && ShadeAt(Y * W + X) == Shade) { ++X; }
				if (Shade) { GMapStrips.Add(FMapStrip{First, X, Y, Shade}); }
			}
		}
		Cache.CellColors.SetNumUninitialized(W * H);
		for (int32 Index = 0; Index < W * H; ++Index)
		{
			const uint8 State = Cache.States.IsValidIndex(Index) ? Cache.States[Index] : static_cast<uint8>(ERTSFogCellState::Unknown);
			Cache.CellColors[Index] = FogStateColor(State);
		}
		Cache.CornerColors.SetNumUninitialized((W + 1) * (H + 1));
		for (int32 VY = 0; VY <= H; ++VY)
		{
			for (int32 VX = 0; VX <= W; ++VX)
			{
				FLinearColor Sum(0.0f, 0.0f, 0.0f, 0.0f);
				int32 Count = 0;
				for (int32 DY = -1; DY <= 0; ++DY)
				{
					for (int32 DX = -1; DX <= 0; ++DX)
					{
						const int32 CX = VX + DX;
						const int32 CY = VY + DY;
						if (CX >= 0 && CX < W && CY >= 0 && CY < H)
						{
							Sum += Cache.CellColors[CY * W + CX];
							++Count;
						}
					}
				}
				Cache.CornerColors[VY * (W + 1) + VX] = Count > 0 ? Sum / static_cast<float>(Count) : FogUnknownColor;
			}
		}
	}

	struct FHudCanvasAccessor : public AHUD
	{
		static UCanvas* GetCanvas(AHUD& InHud)
		{
			return InHud.*(&FHudCanvasAccessor::Canvas);
		}
	};

	void EnsureFogLayerDrawn(AHUD& HUD)
	{
		const APlayerController* PC = HUD.GetOwningPlayerController();
		if (!PC)
		{
			return;
		}
		UWorld* World = PC->GetWorld();
		if (!World)
		{
			return;
		}
		const URTSCombatSimulation* Sim = World->GetSubsystem<URTSCombatSimulation>();
		if (!Sim || !Sim->IsFogOfWarActive())
		{
			return;
		}
		static TWeakObjectPtr<const UWorld> LastFogWorld;
		static uint64 LastFogFrame = MAX_uint64;
		if (LastFogWorld.Get() == World && LastFogFrame == GFrameCounter)
		{
			return;
		}
		LastFogWorld = World;
		LastFogFrame = GFrameCounter;

		const FRTSFogGridInfo Info = Sim->GetFogGridInfo();
		if (Info.Width <= 0 || Info.Height <= 0 || Info.CellSize <= 0.0f)
		{
			return;
		}
		if (GFogLayerCache.World != World || GFogLayerCache.Simulation != Sim || GFogLayerCache.RefreshSerial != Sim->GetFogRefreshSerial()
			|| GFogLayerCache.Width != Info.Width || GFogLayerCache.Height != Info.Height)
		{
			RebuildFogLayerCache(*Sim);
		}
		UCanvas* Canvas = FHudCanvasAccessor::GetCanvas(HUD);
		if (!Canvas)
		{
			return;
		}
		int32 ViewW = 0, ViewH = 0;
		PC->GetViewportSize(ViewW, ViewH);
		if (ViewW <= 0 || ViewH <= 0)
		{
			return;
		}
		const int32 W = GFogLayerCache.Width;
		const int32 H = GFogLayerCache.Height;
		const int32 VW = W + 1;
		const int32 VH = H + 1;
		const int32 VertexCount = VW * VH;
		// The camera matrix is already available on the game canvas. Reuse projected
		// vertices on stationary frames (including terrain updates and pause).
		static TArray<FVector2D> Screen;
		static TArray<uint8> Valid;
		static FMatrix PreviousProjection = FMatrix::Identity;
		static FVector2D PreviousSize = FVector2D::ZeroVector;
		static TWeakObjectPtr<UWorld> ProjectedWorld;
		const FVector2D CanvasSize(Canvas->ClipX, Canvas->ClipY);
		const bool bReproject = ProjectedWorld.Get() != World || PreviousSize != CanvasSize
			|| !PreviousProjection.Equals(Canvas->ViewProjectionMatrix, 0.0) || Screen.Num() != VertexCount;
		if (bReproject)
		{
		ProjectedWorld = World;
		PreviousProjection = Canvas->ViewProjectionMatrix;
		PreviousSize = CanvasSize;
		Screen.SetNumUninitialized(VertexCount);
		Valid.SetNumUninitialized(VertexCount);
		const float MinX = GFogLayerCache.MinX;
		const float MinY = GFogLayerCache.MinY;
		const float Cell = GFogLayerCache.CellSize;
		for (int32 VY = 0; VY < VH; ++VY)
		{
			const double WorldY = static_cast<double>(MinY) + VY * static_cast<double>(Cell);
			for (int32 VX = 0; VX < VW; ++VX)
			{
				const double WorldX = static_cast<double>(MinX) + VX * static_cast<double>(Cell);
				const FVector P = Canvas->Project(FVector(WorldX, WorldY, 0.0));
				const int32 Index = VY * VW + VX;
				Screen[Index] = FVector2D(P.X, P.Y);
				Valid[Index] = (P.Z > 0.0 && FMath::Abs(P.X) < 50000.0 && FMath::Abs(P.Y) < 50000.0) ? 1 : 0;
			}
		}
		}
		TArray<FCanvasUVTri> Triangles;
		Triangles.Reserve(4096);
		const float ViewMaxX = static_cast<float>(ViewW) + 4.0f;
		const float ViewMaxY = static_cast<float>(ViewH) + 4.0f;
		const FVector2D ZeroUV(0.0, 0.0);
		const TArray<FLinearColor>& CornerColors = GFogLayerCache.CornerColors;
		const TArray<FLinearColor>& CellColors = GFogLayerCache.CellColors;
		auto AddTri = [&Triangles, &ZeroUV](const FVector2D& A, const FVector2D& B, const FVector2D& C, const FLinearColor& CA, const FLinearColor& CB, const FLinearColor& CC)
		{
			FCanvasUVTri& Tri = Triangles.AddDefaulted_GetRef();
			Tri.V0_Pos = A;
			Tri.V0_UV = ZeroUV;
			Tri.V0_Color = CA;
			Tri.V1_Pos = B;
			Tri.V1_UV = ZeroUV;
			Tri.V1_Color = CB;
			Tri.V2_Pos = C;
			Tri.V2_UV = ZeroUV;
			Tri.V2_Color = CC;
		};
		for (int32 Y = 0; Y < H; ++Y)
		{
			for (int32 X = 0; X < W; ++X)
			{
				const int32 I00 = Y * VW + X;
				const int32 I10 = I00 + 1;
				const int32 I01 = I00 + VW;
				const int32 I11 = I01 + 1;
				if (!Valid[I00] || !Valid[I10] || !Valid[I01] || !Valid[I11])
				{
					continue;
				}
				const FVector2D& P00 = Screen[I00];
				const FVector2D& P10 = Screen[I10];
				const FVector2D& P11 = Screen[I11];
				const FVector2D& P01 = Screen[I01];
				const double MinSX = FMath::Min(FMath::Min(P00.X, P10.X), FMath::Min(P11.X, P01.X));
				const double MaxSX = FMath::Max(FMath::Max(P00.X, P10.X), FMath::Max(P11.X, P01.X));
				const double MinSY = FMath::Min(FMath::Min(P00.Y, P10.Y), FMath::Min(P11.Y, P01.Y));
				const double MaxSY = FMath::Max(FMath::Max(P00.Y, P10.Y), FMath::Max(P11.Y, P01.Y));
				if (MaxSX < -4.0 || MinSX > ViewMaxX || MaxSY < -4.0 || MinSY > ViewMaxY)
				{
					continue;
				}
				const FLinearColor& C00 = CornerColors[I00];
				const FLinearColor& C10 = CornerColors[I10];
				const FLinearColor& C11 = CornerColors[I11];
				const FLinearColor& C01 = CornerColors[I01];
				const float MaxCornerAlpha = FMath::Max(FMath::Max(C00.A, C10.A), FMath::Max(C11.A, C01.A));
				if (MaxCornerAlpha < 0.004f)
				{
					continue;
				}
				const FLinearColor& CCenter = CellColors[Y * W + X];
				// Coalesce flat interiors in screen space. Keep four triangles only at soft edges.
				if (C00 == CCenter && C10 == CCenter && C11 == CCenter && C01 == CCenter)
				{
					int32 R = I10;
					while (X + 1 < W && Valid[R+1] && Valid[R+VW+1]
						&& CellColors[Y*W+X+1] == CCenter && CornerColors[R+1] == CCenter && CornerColors[R+VW+1] == CCenter)
					{ ++R; ++X; }
					AddTri(P00, Screen[R], Screen[R+VW], CCenter, CCenter, CCenter);
					AddTri(P00, Screen[R+VW], P01, CCenter, CCenter, CCenter);
					continue;
				}
				const FVector2D E1 = P11 - P00;
				const FVector2D E2 = P01 - P10;
				const double Denom = E1.X * E2.Y - E1.Y * E2.X;
				FVector2D PCenter;
				if (FMath::Abs(Denom) > 1.0e-6)
				{
					const FVector2D Diff = P10 - P00;
					const double T = (Diff.X * E2.Y - Diff.Y * E2.X) / Denom;
					PCenter = P00 + E1 * T;
				}
				else
				{
					PCenter = (P00 + P10 + P11 + P01) * 0.25;
				}
				AddTri(PCenter, P00, P10, CCenter, C00, C10);
				AddTri(PCenter, P10, P11, CCenter, C10, C11);
				AddTri(PCenter, P11, P01, CCenter, C11, C01);
				AddTri(PCenter, P01, P00, CCenter, C01, C00);
			}
		}
		if (Triangles.Num() == 0)
		{
			return;
		}
		const FTexture* WhiteTexture = Canvas->DefaultTexture ? static_cast<const FTexture*>(Canvas->DefaultTexture->GetResource()) : nullptr;
		if (!WhiteTexture)
		{
			return;
		}
		FCanvasTriangleItem Item(Triangles, WhiteTexture);
		Item.BlendMode = SE_BLEND_Translucent;
		Canvas->DrawItem(Item);
	}

	void DrawFogLostContactMarkers(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height)
	{
		const FHudFogInfo& Fog = GetHudFogInfo(&Player);
		if (!Fog.bActive || Fog.Memory.Num() == 0 || Width <= 0 || Height <= 0)
		{
			return;
		}
		if (Snapshot.bCampaignEnabled && (Snapshot.bCampaignBriefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Briefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Resolved))
		{
			return;
		}
		const float Scale = FMath::Clamp(Height / 1050.0f, 0.72f, 1.35f);
		const float MemorySeconds = Fog.Simulation ? Fog.Simulation->GetFogGridInfo().MemorySeconds : 6.0f;
		if (MemorySeconds <= 0.0f)
		{
			return;
		}
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		const FLinearColor Amber(1.0f, 0.66f, 0.18f, 1.0f);
		const FLinearColor Dark(0.015f, 0.030f, 0.050f, 1.0f);
		for (const FRTSFogMemoryEntry& Entry : Fog.Memory)
		{
			if (Entry.bCurrentlyVisible)
			{
				continue;
			}
			const float Age = FMath::Max(0.0f, Entry.LastSeenAge);
			if (Age >= MemorySeconds)
			{
				continue;
			}
			const float Fade = FMath::Clamp(1.0f - Age / MemorySeconds, 0.0f, 1.0f);
			if (Fade <= 0.01f)
			{
				continue;
			}
			FVector2D Center;
			if (!Player.ProjectWorldLocationToScreen(Entry.LastSeenLocation + FVector(0.0, 0.0, 16.0), Center))
			{
				continue;
			}
			if (Center.X < -40.0 || Center.Y < -40.0 || Center.X > Width + 40.0 || Center.Y > Height + 40.0)
			{
				continue;
			}
			const float Radius = 15.0f * Scale;
			const FVector2D Tips[4] = {
				Center + FVector2D(0.0, -Radius),
				Center + FVector2D(Radius, 0.0),
				Center + FVector2D(0.0, Radius),
				Center + FVector2D(-Radius, 0.0)
			};
			const FLinearColor AmberF(Amber.R, Amber.G, Amber.B, 0.92f * Fade);
			const FLinearColor DarkF(Dark.R, Dark.G, Dark.B, 0.55f * Fade);
			for (int32 Side = 0; Side < 4; ++Side)
			{
				const FVector2D& A = Tips[Side];
				const FVector2D& B = Tips[(Side + 1) % 4];
				const int32 Dashes = 3;
				for (int32 Dash = 0; Dash < Dashes; ++Dash)
				{
					const double T0 = (Dash + 0.10) / Dashes;
					const double T1 = (Dash + 0.72) / Dashes;
					const FVector2D P0 = FMath::Lerp(A, B, T0);
					const FVector2D P1 = FMath::Lerp(A, B, T1);
					HUD.DrawLine(P0.X, P0.Y, P1.X, P1.Y, DarkF, 3.5f * Scale);
					HUD.DrawLine(P0.X, P0.Y, P1.X, P1.Y, AmberF, 1.8f * Scale);
				}
			}
			if (Font)
			{
				const float MarkScale = 0.86f * Scale;
				float TextW = 0.0f, TextH = 0.0f;
				HUD.GetTextSize(TEXT("?"), TextW, TextH, Font, MarkScale);
				HUD.DrawText(TEXT("?"), AmberF, Center.X - TextW * 0.5f, Center.Y - TextH * 0.5f, Font, MarkScale);
			}
		}
	}

	void DrawTacticalMap(AHUD&, UFont*, const FHudFogInfo&, const FRTSCombatSnapshot&, int32, int32, float);

	void DrawCombatRing(AHUD& HUD, const FVector2D& Center, float Radius, const FLinearColor& Color, float Thickness, int32 Segments = 20)
	{
		if (Radius <= 1.0f)
		{
			return;
		}
		FVector2D Previous(Center.X + Radius, Center.Y);
		for (int32 Index = 1; Index <= Segments; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			const FVector2D Next(Center.X + FMath::Cos(Angle) * Radius, Center.Y + FMath::Sin(Angle) * Radius);
			HUD.DrawLine(Previous.X, Previous.Y, Next.X, Next.Y, Color, Thickness);
			Previous = Next;
		}
	}

	FString SquadDisplayName(FName GroupKey)
	{
		const FString Key = GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1"))) { return TEXT("G1 蓝队"); }
		if (Key.EndsWith(TEXT("G3"))) { return TEXT("G3 青队"); }
		if (Key.EndsWith(TEXT("G2"))) { return TEXT("G2 红队"); }
		if (Key.EndsWith(TEXT("G4"))) { return TEXT("G4 增援"); }
		if (Key.EndsWith(TEXT("G5"))) { return TEXT("G5 反甲"); }
		if (Key.EndsWith(TEXT("G6"))) { return TEXT("G6 装甲车"); }
		if (Key.EndsWith(TEXT("G7"))) { return TEXT("G7 装甲车"); }
		return Key;
	}

	struct FHudCoverSegment
	{
		FName Id;
		FString Label;
		FVector Anchor = FVector::ZeroVector;
		TArray<FVector> Slots;
	};

	FHudCoverSegment MakeHudCoverSegment(FName Id, const FVector& Start, const FVector& End, const FVector& Normal, float SlotOffset, float Spacing, int32 Capacity)
	{
		FHudCoverSegment Out;
		Out.Id = Id;
		Out.Label = Id.ToString();
		const FVector Delta = End - Start;
		const double Length = Delta.Size2D();
		const FVector Tangent = Length > KINDA_SMALL_NUMBER ? Delta.GetSafeNormal2D() : FVector::ForwardVector;
		const FVector Center = (Start + End) * 0.5;
		FVector ProtectNormal = Normal.GetSafeNormal2D();
		if (ProtectNormal.IsNearlyZero())
		{
			ProtectNormal = FVector::CrossProduct(FVector::UpVector, Tangent).GetSafeNormal2D();
		}
		Out.Anchor = Center + ProtectNormal * SlotOffset;
		const double HalfSpan = Length * 0.5;
		for (int32 SlotIndex = 0; SlotIndex < Capacity; ++SlotIndex)
		{
			const double Lateral = Capacity == 1 ? 0.0 : (SlotIndex - (Capacity - 1) * 0.5) * Spacing;
			const double ClampedLateral = FMath::Clamp(Lateral, -FMath::Max(0.0, HalfSpan - 40.0), FMath::Max(0.0, HalfSpan - 40.0));
			Out.Slots.Add(Center + Tangent * ClampedLateral + ProtectNormal * SlotOffset);
		}
		return Out;
	}

	const TArray<FHudCoverSegment>& GetHudCoverSegments()
	{
		static const TArray<FHudCoverSegment> Segments = []() -> TArray<FHudCoverSegment>
		{
			TArray<FHudCoverSegment> Out;
			// Mirrors URTSCombatSimulation::InitializeCoverSegments; same authored Test_Combat cover points.
			const double WallYaw = FMath::DegreesToRadians(-60.26);
			const FVector WallTangent(FMath::Cos(WallYaw), FMath::Sin(WallYaw), 0.0);
			const FVector WallNormal(-WallTangent.Y, WallTangent.X, 0.0);
			const FVector WallCenter(-1186.5, -63.7, 0.0);
			const FVector WallStart = WallCenter - WallTangent * 450.0;
			const FVector WallEnd = WallCenter + WallTangent * 450.0;
			Out.Add(MakeHudCoverSegment(FName(TEXT("Wall_Main_E")), WallStart, WallEnd, WallNormal, 210.0f, 300.0f, 3));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Wall_Main_W")), WallStart, WallEnd, -WallNormal, 210.0f, 300.0f, 3));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Container_Azure_A_S")), FVector(-3030.0, -2415.0, 0.0), FVector(-2570.0, -2415.0, 0.0), FVector(0.0, -1.0, 0.0), 185.0f, 280.0f, 2));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Container_Amber_B_S")), FVector(-2980.0, -1910.0, 0.0), FVector(-2620.0, -1910.0, 0.0), FVector(0.0, -1.0, 0.0), 185.0f, 280.0f, 1));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Tank_Main_E")), FVector(220.0, -1290.0, 0.0), FVector(220.0, -1010.0, 0.0), FVector(1.0, 0.0, 0.0), 185.0f, 280.0f, 1));
			return Out;
		}();
		return Segments;
	}

	void DrawWorldTag(AHUD& HUD, UFont* Font, const FString& Text, const FVector2D& Screen, const FLinearColor& Color, float Scale, bool bCenter)
	{
		if (!Font || Text.IsEmpty())
		{
			return;
		}
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Text, TextW, TextH, Font, Scale);
		const float X = bCenter ? Screen.X - TextW * 0.5f : Screen.X;
		const float Y = Screen.Y;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.74f), X - 4.0f * Scale, Y - 2.0f * Scale, TextW + 8.0f * Scale, TextH + 4.0f * Scale);
		HUD.DrawText(Text, Color, X, Y, Font, Scale);
	}

	struct FHudEnemyGroupTagSpec
	{
		const TCHAR* Suffix;
		const TCHAR* Label;
		FLinearColor TextColor;
		FLinearColor AccentColor;
	};

	// P9: one neutral callout per enemy squad (G8 / G9), anchored to a real visible living member only.
	void DrawEnemyGroupTags(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const FHudFogInfo& Fog, int32 Width, int32 Height, float Scale, float TopSafeY)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		const FHudEnemyGroupTagSpec Specs[] = {
			{ TEXT("G8"), TEXT("G8"), FLinearColor(1.0f, 0.88f, 0.70f, 1.0f), FLinearColor(1.0f, 0.46f, 0.16f, 1.0f) },
			{ TEXT("G9"), TEXT("G9"), FLinearColor(1.0f, 0.90f, 0.62f, 1.0f), FLinearColor(1.0f, 0.68f, 0.16f, 1.0f) },
		};
		const float TagScale = 0.72f * Scale;
		const float BarStackH = 18.0f * Scale;
		const float Margin = 8.0f * Scale;
		TArray<FBox2D, TInlineAllocator<2>> Placed;
		for (const FHudEnemyGroupTagSpec& Spec : Specs)
		{
			const FString Suffix(Spec.Suffix);
			bool bFound = false;
			FVector2D AnchorScreen = FVector2D::ZeroVector;
			for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
			{
				if (!Unit.bAlive || Unit.Faction != ERTSCombatFaction::Enemy)
				{
					continue;
				}
				if (!Unit.GroupKey.ToString().EndsWith(Suffix))
				{
					continue;
				}
				if (!IsHudUnitVisible(Fog, Unit))
				{
					continue;
				}
				FVector2D Screen;
				if (!Player.ProjectWorldLocationToScreen(Unit.Location + FVector(0.0, 0.0, 408.0), Screen))
				{
					continue;
				}
				if (Screen.X < 0.0f || Screen.Y < 0.0f || Screen.X > Width || Screen.Y > Height)
				{
					continue;
				}
				// Anchor to a visible member (lowest on screen keeps the callout away from the top HUD).
				if (!bFound || Screen.Y > AnchorScreen.Y)
				{
					bFound = true;
					AnchorScreen = Screen;
				}
			}
			if (!bFound)
			{
				continue;
			}
			float TextW = 0.0f, TextH = 0.0f;
			HUD.GetTextSize(Spec.Label, TextW, TextH, Font, TagScale);
			const float X = FMath::Clamp(AnchorScreen.X - TextW * 0.5f, Margin, FMath::Max(Margin, Width - TextW - Margin));
			float Y = AnchorScreen.Y - TextH - 12.0f * Scale;
			if (Y < TopSafeY)
			{
				// Never cover the top HUD: drop the callout below the unit's bar stack instead.
				Y = AnchorScreen.Y + BarStackH + 8.0f * Scale;
			}
			FBox2D Rect(FVector2D(X - 6.0f * Scale, Y - 4.0f * Scale), FVector2D(X + TextW + 6.0f * Scale, Y + TextH + 4.0f * Scale));
			for (const FBox2D& Other : Placed)
			{
				if (Rect.Intersect(Other))
				{
					const float Shift = Other.Max.Y - Rect.Min.Y + 6.0f * Scale;
					Y += Shift;
					Rect = FBox2D(FVector2D(X - 6.0f * Scale, Y - 4.0f * Scale), FVector2D(X + TextW + 6.0f * Scale, Y + TextH + 4.0f * Scale));
				}
			}
			if (Rect.Min.Y < TopSafeY || Rect.Max.Y > Height - 2.0f * Scale)
			{
				continue;
			}
			HUD.DrawRect(Spec.AccentColor, Rect.Min.X - 2.0f * Scale, Rect.Min.Y - 2.0f * Scale, Rect.GetSize().X + 4.0f * Scale, Rect.GetSize().Y + 4.0f * Scale);
			DrawWorldTag(HUD, Font, Spec.Label, FVector2D(X, Y), Spec.TextColor, TagScale, false);
			Placed.Add(Rect);
		}
	}

	void DrawCombatCoverPoints(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const TArray<FName>& SelectedGroups, int32 Width, int32 Height, float Scale)
	{
		if (SelectedGroups.IsEmpty() || Width <= 0 || Height <= 0)
		{
			return;
		}
		TSet<FName> Selected;
		bool bHasFriendlySelection = false;
		for (FName Group : SelectedGroups)
		{
			Selected.Add(Group);
			for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
			{
				if (Squad.GroupKey == Group && Squad.Faction == ERTSCombatFaction::Friendly)
				{
					bHasFriendlySelection = true;
					break;
				}
			}
		}
		if (!bHasFriendlySelection)
		{
			return;
		}

		TSet<FName> SelectedCoverSegments;
		TSet<FName> ReservedSegments;
		for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
		{
			if (Squad.Faction != ERTSCombatFaction::Friendly || !Squad.bCoverReserved || Squad.CoverSegmentId.IsNone())
			{
				continue;
			}
			ReservedSegments.Add(Squad.CoverSegmentId);
			if (Selected.Contains(Squad.GroupKey))
			{
				SelectedCoverSegments.Add(Squad.CoverSegmentId);
			}
		}

		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		const float TagScale = 0.60f * Scale;
		for (const FHudCoverSegment& Segment : GetHudCoverSegments())
		{
			const bool bSelectedReserved = SelectedCoverSegments.Contains(Segment.Id);
			const bool bOtherReserved = ReservedSegments.Contains(Segment.Id) && !bSelectedReserved;
			const FLinearColor SegmentColor = bSelectedReserved ? Mint : (bOtherReserved ? CombatAmber : FLinearColor(0.58f, 0.78f, 0.88f));
			int32 OccupiedCount = 0;
			for (int32 SlotIndex = 0; SlotIndex < Segment.Slots.Num(); ++SlotIndex)
			{
				const FRTSCombatUnitSnapshot* Occupant = nullptr;
			for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
				{
					if (Unit.bAlive && Unit.CoverSegmentId == Segment.Id && Unit.CoverSlotIndex == SlotIndex)
					{
						if (!IsHudUnitVisible(GetHudFogInfo(&Player), Unit))
						{
							continue;
						}
						Occupant = &Unit;
						break;
					}
				}
				if (Occupant && Occupant->bInCover)
				{
					++OccupiedCount;
				}
				FVector2D Point;
				if (!Player.ProjectWorldLocationToScreen(Segment.Slots[SlotIndex] + FVector(0.0, 0.0, 6.0), Point))
				{
					continue;
				}
				if (Point.X < -40.0 || Point.Y < -40.0 || Point.X > Width + 40.0 || Point.Y > Height + 40.0)
				{
					continue;
				}
				FLinearColor SlotColor = SegmentColor;
				if (Occupant)
				{
					if (Occupant->bInCover && Occupant->bCoverDirectionProtected) { SlotColor = FLinearColor(0.30f, 1.0f, 0.56f); }
					else if (Occupant->bInCover) { SlotColor = CombatCyan; }
					else if (Occupant->bCoverMoving) { SlotColor = CombatAmber; }
				}
				const float Radius = (Occupant || bSelectedReserved ? 14.0f : 9.0f) * Scale;
				DrawCombatRing(HUD, Point, Radius, FLinearColor(Ink.R, Ink.G, Ink.B, 0.86f), 4.0f * Scale, 16);
				DrawCombatRing(HUD, Point, Radius, SlotColor, 2.0f * Scale, 16);
				HUD.DrawRect(SlotColor, Point.X - 2.0f * Scale, Point.Y - 2.0f * Scale, 4.0f * Scale, 4.0f * Scale);
			}

			FVector2D AnchorScreen;
			if (Font && Player.ProjectWorldLocationToScreen(Segment.Anchor + FVector(0.0, 0.0, 95.0), AnchorScreen)
				&& AnchorScreen.X > 20.0 && AnchorScreen.Y > 20.0 && AnchorScreen.X < Width - 20.0 && AnchorScreen.Y < Height - 20.0)
			{
				FString Label = FString::Printf(TEXT("掩体 %s · %d槽"), *Segment.Label, Segment.Slots.Num());
				if (bSelectedReserved)
				{
					Label = FString::Printf(TEXT("掩体 %s · 预订 %d槽 · 到位 %d"), *Segment.Label, Segment.Slots.Num(), OccupiedCount);
				}
				DrawWorldTag(HUD, Font, Label, AnchorScreen, FLinearColor(SegmentColor.R, SegmentColor.G, SegmentColor.B, 0.96f), TagScale, true);
			}
		}
	}

	struct FCommandStatusLine
	{
		FString Text;
		FLinearColor Color;
	};

	void DrawCombatCommandPanel(AHUD& HUD, UFont* Font, const FRTSCombatSnapshot& Snapshot, const TArray<FName>& SelectedGroups, const FRTSCombatTuning& Tuning, float Scale, int32 Width, int32 Height)
	{
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		TArray<FCommandStatusLine> Lines;
		Lines.Add({TEXT("友队指令  ·  C 找掩体  ·  R 撤退"), FLinearColor(0.86f, 0.97f, 1.0f, 0.98f)});
		TSet<FName> Seen;
		bool bAnySquad = false;
		for (FName Group : SelectedGroups)
		{
			if (Seen.Contains(Group))
			{
				continue;
			}
			Seen.Add(Group);
			const FRTSCombatSquadSnapshot* Squad = nullptr;
			for (const FRTSCombatSquadSnapshot& Entry : Snapshot.Squads)
			{
				if (Entry.GroupKey == Group)
				{
					Squad = &Entry;
					break;
				}
			}
			if (!Squad || Squad->Faction != ERTSCombatFaction::Friendly)
			{
				continue;
			}
			bAnySquad = true;
			const FLinearColor GroupColor = CombatGroupColor(Squad->GroupKey, Squad->Faction);
			const FLinearColor BrightGroup = FMath::Lerp(GroupColor, FLinearColor::White, 0.42f);
			Lines.Add({FString::Printf(TEXT("%s  ·  存活 %d/%d"), *SquadDisplayName(Squad->GroupKey), Squad->AliveCount, Squad->TotalCount), BrightGroup});

			int32 InCoverCount = 0;
			int32 DirectionProtectedCount = 0;
			int32 MovingCount = 0;
			for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
			{
				if (!Unit.bAlive || Unit.GroupKey != Squad->GroupKey)
				{
					continue;
				}
				if (Unit.bInCover)
				{
					++InCoverCount;
					if (Unit.bCoverDirectionProtected)
					{
						++DirectionProtectedCount;
					}
				}
				if (Unit.bCoverMoving)
				{
					++MovingCount;
				}
			}

			FString Condition;
			FLinearColor PressureColor(0.90f, 0.95f, 1.0f, 0.96f);
			if (Squad->bMoraleBroken)
			{
				Condition = TEXT("  ·  士气崩溃");
				PressureColor = FLinearColor(1.0f, 0.46f, 0.38f, 1.0f);
			}
			else if (Squad->bRetreating)
			{
				Condition = TEXT("  ·  撤退中");
				PressureColor = CombatAmber;
			}
			else if (Squad->bSuppressed)
			{
				Condition = TEXT("  ·  受压制");
				PressureColor = CombatAmber;
			}
			Lines.Add({FString::Printf(TEXT("小队压制 %.0f%%  ·  士气 %.0f%%%s"), Squad->Suppression, Squad->Morale, *Condition), PressureColor});

			const FString CoverName = Squad->CoverSegmentId.IsNone() ? FString(TEXT("无")) : Squad->CoverSegmentId.ToString();
			FString CoverLine = FString::Printf(TEXT("掩体 %s  ·  预订 %d 槽  ·  实际受保护人数 %d/%d"), *CoverName, Squad->CoverReservedSlots, InCoverCount, Squad->AliveCount);
			if (InCoverCount > 0 && DirectionProtectedCount != InCoverCount)
			{
				CoverLine += FString::Printf(TEXT("（朝向有效 %d）"), DirectionProtectedCount);
			}
			if (MovingCount > 0)
			{
				CoverLine += FString::Printf(TEXT("  ·  移动中 %d"), MovingCount);
			}
			const FLinearColor CoverColor = Squad->bCoverReserved ? FLinearColor(0.78f, 1.0f, 0.92f, 0.98f) : FLinearColor(0.72f, 0.82f, 0.88f, 0.94f);
			Lines.Add({CoverLine, CoverColor});

			FString RetreatLine;
			FLinearColor RetreatColor(0.80f, 0.90f, 0.96f, 0.96f);
			switch (Squad->RetreatPhase)
			{
			case ERTSCombatRetreatPhase::Moving:
				RetreatLine = FString::Printf(TEXT("撤退恢复 未开始  ·  撤退移动中（%.0fs 尝试 %d 失败 %d）"), Tuning.RetreatTimeoutSeconds, Squad->RetreatAttempts, Squad->RetreatFailures);
				RetreatColor = CombatAmber;
				break;
			case ERTSCombatRetreatPhase::RetryCooldown:
				RetreatLine = FString::Printf(TEXT("撤退恢复 重试冷却 %.1fs  ·  失败 %d"), Squad->RetreatCooldown, Squad->RetreatFailures);
				RetreatColor = FLinearColor(1.0f, 0.56f, 0.36f, 0.98f);
				break;
			case ERTSCombatRetreatPhase::Recovering:
				RetreatLine = FString::Printf(TEXT("撤退恢复 恢复中  ·  安全 %.1f/%.1fs"), Squad->SafeSeconds, Tuning.SafeRecoverySeconds);
				RetreatColor = FLinearColor(0.34f, 1.0f, 0.62f, 0.98f);
				break;
			default:
				if (Squad->RetreatCooldown > 0.0f)
				{
					RetreatLine = FString::Printf(TEXT("撤退恢复 已完成  ·  冷却 %.1fs"), Squad->RetreatCooldown);
					RetreatColor = FLinearColor(0.72f, 0.92f, 0.86f, 0.96f);
				}
				else if (Squad->bRetreating)
				{
					RetreatLine = TEXT("撤退恢复 撤退中");
					RetreatColor = CombatAmber;
				}
				else
				{
					RetreatLine = TEXT("撤退恢复 无  ·  可按 R 撤退");
				}
				break;
			}
			Lines.Add({RetreatLine, RetreatColor});
		}
		if (!bAnySquad)
		{
			Lines.Add({TEXT("未选中有效友队 · 左键点击友方小队"), FLinearColor(0.72f, 0.82f, 0.88f, 0.94f)});
		}

		const float TextScale = 0.72f * Scale;
		float MaxTextW = 0.0f, LineH = 0.0f;
		for (const FCommandStatusLine& Line : Lines)
		{
			float TextW = 0.0f, TextH = 0.0f;
			HUD.GetTextSize(Line.Text, TextW, TextH, Font, TextScale);
			MaxTextW = FMath::Max(MaxTextW, TextW);
			LineH = FMath::Max(LineH, TextH);
		}
		const float PadX = 12.0f * Scale;
		const float PadY = 9.0f * Scale;
		const float RowGap = 3.5f * Scale;
		const float PanelW = MaxTextW + 2.0f * PadX;
		const float PanelH = 2.0f * PadY + LineH * Lines.Num() + RowGap * FMath::Max(0, Lines.Num() - 1);
		const float CountScale = FMath::Clamp(Height / 740.0f, 0.95f, 1.8f);
		const float PanelX = 18.0f * CountScale;
		const float PanelY = 78.0f * CountScale;
		if (PanelY + PanelH > Height - 110.0f * Scale)
		{
			return;
		}
		GCommandPanelRect = FBox2D(FVector2D(PanelX, PanelY), FVector2D(PanelX + PanelW, PanelY + PanelH));
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.84f), PanelX, PanelY, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.92f), PanelX, PanelY, 3.0f * Scale, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.55f), PanelX, PanelY, PanelW, 1.5f * Scale);
		float CursorY = PanelY + PadY;
		for (const FCommandStatusLine& Line : Lines)
		{
			HUD.DrawText(Line.Text, Line.Color, PanelX + PadX, CursorY, Font, TextScale);
			CursorY += LineH + RowGap;
		}
	}

	FString FormatCapturePoints(float Value)
	{
		const int32 Rounded = FMath::RoundToInt(Value);
		if (FMath::Abs(Value - static_cast<float>(Rounded)) < 0.05f)
		{
			return FString::Printf(TEXT("%d"), Rounded);
		}
		return FString::Printf(TEXT("%.1f"), Value);
	}

	FString FormatMatchClock(float Seconds)
	{
		const int32 TotalSeconds = FMath::Clamp(FMath::CeilToInt(Seconds - 0.01f), 0, 99 * 60 + 59);
		return FString::Printf(TEXT("%02d:%02d"), TotalSeconds / 60, TotalSeconds % 60);
	}

	float CaptureFullSeconds()
	{
		const FRTSCaptureConfig Config = RTSCaptureRules::MakeDefaultConfig();
		return FMath::Max(0.1f, static_cast<float>(Config.CaptureTicks) * static_cast<float>(Config.TickSeconds));
	}

	FString CaptureReasonChinese(const FRTSCombatSnapshot& Snapshot)
	{
		switch (Snapshot.CaptureEndReason)
		{
		case ERTSCaptureEndReason::Elimination: return TEXT("全灭");
		case ERTSCaptureEndReason::ScoreLimit: return TEXT("积分达标");
		case ERTSCaptureEndReason::TimeExpired: return TEXT("时间到");
		default:
			return Snapshot.CaptureReason.IsEmpty() ? FString(TEXT("结束")) : Snapshot.CaptureReason;
		}
	}

	FLinearColor CaptureFriendlyColor() { return FLinearColor(0.10f, 0.62f, 1.0f, 1.0f); }
	FLinearColor CaptureFriendlyBright() { return FLinearColor(0.42f, 0.95f, 1.0f, 1.0f); }
	FLinearColor CaptureEnemyColor() { return FLinearColor(1.0f, 0.42f, 0.16f, 1.0f); }
	FLinearColor CaptureEnemyBright() { return FLinearColor(1.0f, 0.62f, 0.22f, 1.0f); }

	FLinearColor CaptureOwnerAccent(const FRTSCombatSnapshot& Snapshot)
	{
		if (Snapshot.bCaptureContested && Snapshot.Outcome == ERTSCombatOutcome::Ongoing)
		{
			return FLinearColor(1.0f, 0.82f, 0.32f, 1.0f);
		}
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly) { return CaptureFriendlyBright(); }
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy) { return CaptureEnemyColor(); }
		return FLinearColor(0.80f, 0.90f, 0.96f, 0.92f);
	}

	FString DescribeCaptureStatus(const FRTSCombatSnapshot& Snapshot, FLinearColor& OutColor)
	{
		const float FullSeconds = CaptureFullSeconds();
		const float Progress = Snapshot.CaptureProgressSeconds;
		const float AbsProgress = FMath::Abs(Progress);
		const FLinearColor FriendlyText(0.62f, 0.94f, 1.0f, 0.98f);
		const FLinearColor EnemyText(1.0f, 0.72f, 0.54f, 0.98f);
		const FLinearColor NeutralText(0.84f, 0.91f, 0.96f, 0.96f);
		OutColor = NeutralText;
		if (Snapshot.Outcome != ERTSCombatOutcome::Ongoing)
		{
			if (Snapshot.Outcome == ERTSCombatOutcome::FriendlyVictory) { OutColor = FLinearColor(0.46f, 1.0f, 0.76f, 1.0f); }
			else if (Snapshot.Outcome == ERTSCombatOutcome::EnemyVictory) { OutColor = FLinearColor(1.0f, 0.54f, 0.42f, 1.0f); }
			else { OutColor = FLinearColor(1.0f, 0.80f, 0.34f, 1.0f); }
			return FString::Printf(TEXT("比赛结束 · %s"), *CaptureReasonChinese(Snapshot));
		}
		if (Snapshot.bBufferActive)
		{
			OutColor = FLinearColor(0.74f, 0.90f, 1.0f, 0.96f);
			return FString::Printf(TEXT("备战缓冲 %.1f 秒 · 不占领不计分"), Snapshot.BufferRemaining);
		}
		if (Snapshot.bCaptureContested)
		{
			OutColor = FLinearColor(1.0f, 0.82f, 0.32f, 1.0f);
			return TEXT("争夺中 · 双方停分");
		}
		if (Snapshot.bFriendlyInCaptureZone)
		{
			OutColor = FriendlyText;
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy)
			{
				return FString::Printf(TEXT("正在解除红方控制 · 还需 %.1f 秒"), FMath::Clamp(AbsProgress, 0.0f, FullSeconds));
			}
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly)
			{
				if (Snapshot.bFriendlyScoringNow) { return TEXT("蓝方控制 · +1 分/秒"); }
				return FString::Printf(TEXT("蓝方控制 · 补回进度 还需 %.1f 秒"), FMath::Clamp(FullSeconds - AbsProgress, 0.0f, FullSeconds));
			}
			const float Remaining = FMath::Clamp(FullSeconds - Progress, 0.0f, FullSeconds * 2.0f);
			return FString::Printf(TEXT("蓝方接管中 · 还需 %.1f 秒"), Remaining);
		}
		if (Snapshot.bEnemyInCaptureZone)
		{
			OutColor = EnemyText;
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly)
			{
				return FString::Printf(TEXT("正在解除蓝方控制 · 还需 %.1f 秒"), FMath::Clamp(AbsProgress, 0.0f, FullSeconds));
			}
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy)
			{
				if (Snapshot.bEnemyScoringNow) { return TEXT("红方控制 · +1 分/秒"); }
				return FString::Printf(TEXT("红方控制 · 补回进度 还需 %.1f 秒"), FMath::Clamp(FullSeconds - AbsProgress, 0.0f, FullSeconds));
			}
			const float Remaining = FMath::Clamp(FullSeconds + Progress, 0.0f, FullSeconds * 2.0f);
			return FString::Printf(TEXT("红方接管中 · 还需 %.1f 秒"), Remaining);
		}
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly)
		{
			OutColor = FLinearColor(0.68f, 0.88f, 0.98f, 0.96f);
			return TEXT("蓝方控制 · 无人驻守，暂停得分");
		}
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy)
		{
			OutColor = FLinearColor(1.0f, 0.76f, 0.62f, 0.96f);
			return TEXT("红方控制 · 无人驻守，暂停得分");
		}
		if (AbsProgress > 0.01f)
		{
			return FString::Printf(TEXT("无人驻守 · 进度回落 还需 %.1f 秒"), FMath::Clamp(AbsProgress, 0.0f, FullSeconds));
		}
		return TEXT("中立 · 进入 A 区即可占领");
	}

	FString DescribeCaptureShortStatus(const FRTSCombatSnapshot& Snapshot)
	{
		if (Snapshot.Outcome != ERTSCombatOutcome::Ongoing)
		{
			return FString::Printf(TEXT("比赛结束 · %s"), *CaptureReasonChinese(Snapshot));
		}
		if (Snapshot.bBufferActive) { return TEXT("备战缓冲"); }
		if (Snapshot.bCaptureContested) { return TEXT("争夺中 · 双方停分"); }
		if (Snapshot.bFriendlyInCaptureZone)
		{
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy) { return TEXT("解除红方控制中"); }
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly)
			{
				return Snapshot.bFriendlyScoringNow ? FString(TEXT("蓝方控制 · +1/秒")) : FString(TEXT("蓝方补回进度"));
			}
			return TEXT("蓝方接管中");
		}
		if (Snapshot.bEnemyInCaptureZone)
		{
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly) { return TEXT("解除蓝方控制中"); }
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy)
			{
				return Snapshot.bEnemyScoringNow ? FString(TEXT("红方控制 · +1/秒")) : FString(TEXT("红方补回进度"));
			}
			return TEXT("红方接管中");
		}
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly) { return TEXT("蓝方控制 · 无人驻守"); }
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy) { return TEXT("红方控制 · 无人驻守"); }
		if (FMath::Abs(Snapshot.CaptureProgressSeconds) > 0.01f) { return TEXT("进度回落中"); }
		return TEXT("中立 · 可占领");
	}

	void DrawCaptureGradientBar(AHUD& HUD, float X, float Y, float W, float H, float Pct, bool bFriendly)
	{
		const float FillW = W * FMath::Clamp(Pct, 0.0f, 1.0f);
		if (FillW <= 0.5f)
		{
			return;
		}
		const int32 Chunks = 12;
		for (int32 Index = 0; Index < Chunks; ++Index)
		{
			const float A = W * static_cast<float>(Index) / Chunks;
			if (A >= FillW) { break; }
			const float B = FMath::Min(W * static_cast<float>(Index + 1) / Chunks, FillW);
			const float Mid = ((A + B) * 0.5f) / FMath::Max(W, 1.0f);
			FLinearColor Color = bFriendly
				? FMath::Lerp(FLinearColor(0.06f, 0.46f, 1.0f, 1.0f), FLinearColor(0.40f, 0.96f, 1.0f, 1.0f), Mid)
				: FMath::Lerp(FLinearColor(1.0f, 0.24f, 0.12f, 1.0f), FLinearColor(1.0f, 0.62f, 0.18f, 1.0f), Mid);
			Color.A = 1.0f;
			HUD.DrawRect(Color, X + A, Y, B - A, H);
		}
	}

	FString CampaignRelayBadgeStatus(const FRTSCombatSnapshot& Snapshot)
	{
		switch (Snapshot.CampaignPhase)
		{
		case ERTSCampaignPhase::Defend:
			if (Snapshot.bCaptureContested) { return TEXT("争夺中 · 上传暂停"); }
			if (!Snapshot.bFriendlyInCaptureZone) { return TEXT("已离圈 · 上传暂停"); }
			return TEXT("独守上传中");
		case ERTSCampaignPhase::Evacuate:
			if (Snapshot.bCaptureContested) { return TEXT("A 区争夺中"); }
			return Snapshot.bFriendlyInCaptureZone ? TEXT("A 中继站 · 已接通") : TEXT("坐标已锁定");
		default:
			if (Snapshot.bCaptureContested) { return TEXT("争夺中 · 接管暂停"); }
			if (Snapshot.bFriendlyInCaptureZone)
			{
				return Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy ? TEXT("解除红方控制中") : TEXT("接管中 · 保持驻留");
			}
			if (Snapshot.bEnemyInCaptureZone) { return TEXT("红方推进中"); }
			if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly) { return TEXT("A 中继站 · 已接通"); }
			return TEXT("进入 A 区开始接管");
		}
	}

	void DrawCaptureZone(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height, float Scale)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		const float FullSeconds = CaptureFullSeconds();
		const int32 Segments = 48;
		const FVector Base(Snapshot.CaptureCenter.X, Snapshot.CaptureCenter.Y, Snapshot.CaptureCenter.Z + 6.0);
		const double Radius = FMath::Max(1.0, static_cast<double>(Snapshot.CaptureRadius));
		TArray<FVector2D> Points;
		Points.SetNum(Segments);
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			const FVector World = Base + FVector(FMath::Cos(Angle) * Radius, FMath::Sin(Angle) * Radius, 0.0);
			if (!Player.ProjectWorldLocationToScreen(World, Points[Index]))
			{
				return;
			}
		}
		FVector2D MinPt = Points[0];
		FVector2D MaxPt = Points[0];
		for (int32 Index = 1; Index < Segments; ++Index)
		{
			MinPt.X = FMath::Min(MinPt.X, Points[Index].X);
			MinPt.Y = FMath::Min(MinPt.Y, Points[Index].Y);
			MaxPt.X = FMath::Max(MaxPt.X, Points[Index].X);
			MaxPt.Y = FMath::Max(MaxPt.Y, Points[Index].Y);
		}
		if (MaxPt.X < -60.0f || MinPt.X > Width + 60.0f || MaxPt.Y < -60.0f || MinPt.Y > Height + 60.0f)
		{
			return;
		}

		// Sweep clockwise on screen starting from the top-most ring vertex.
		int32 StartIndex = 0;
		for (int32 Index = 1; Index < Segments; ++Index)
		{
			if (Points[Index].Y < Points[StartIndex].Y || (Points[Index].Y == Points[StartIndex].Y && Points[Index].X < Points[StartIndex].X))
			{
				StartIndex = Index;
			}
		}
		const int32 NextIndex = (StartIndex + 1) % Segments;
		const int32 PrevIndex = (StartIndex + Segments - 1) % Segments;
		const int32 Step = Points[NextIndex].X >= Points[PrevIndex].X ? 1 : -1;

		const float Progress = Snapshot.CaptureProgressSeconds;
		const float Fraction = FMath::Clamp(FMath::Abs(Progress) / FullSeconds, 0.0f, 1.0f);
		const int32 FilledSegments = FMath::RoundToInt(Fraction * Segments);
		const bool bContested = Snapshot.bCaptureContested && Snapshot.Outcome == ERTSCombatOutcome::Ongoing;
		const FLinearColor FriendlyLine = CaptureFriendlyBright();
		const FLinearColor EnemyLine = CaptureEnemyColor();
		const FLinearColor ProgressColor = Progress >= 0.0f ? FriendlyLine : EnemyLine;
		FLinearColor BaseColor(0.68f, 0.80f, 0.90f, 0.40f);
		if (Snapshot.CaptureOwner == ERTSCaptureOwner::Friendly) { BaseColor = FLinearColor(FriendlyLine.R, FriendlyLine.G, FriendlyLine.B, 0.30f); }
		else if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy) { BaseColor = FLinearColor(EnemyLine.R, EnemyLine.G, EnemyLine.B, 0.34f); }
		const float Thin = 3.0f * Scale;
		const float Edge = 6.0f * Scale;
		const FLinearColor Dark(Ink.R, Ink.G, Ink.B, 0.80f);
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const int32 A = ((StartIndex + Step * Index) % Segments + Segments) % Segments;
			const int32 B = ((StartIndex + Step * (Index + 1)) % Segments + Segments) % Segments;
			const FVector2D P0 = FMath::Lerp(Points[A], Points[B], 0.10);
			const FVector2D P1 = FMath::Lerp(Points[A], Points[B], 0.90);
			FLinearColor Color = BaseColor;
			if (bContested)
			{
				Color = (Index % 2 == 0) ? FriendlyLine : EnemyLine;
				Color.A = 0.98f;
			}
			else if (Index < FilledSegments)
			{
				Color = ProgressColor;
				Color.A = 0.98f;
			}
			HUD.DrawLine(P0.X, P0.Y, P1.X, P1.Y, Dark, Edge);
			const float SegmentWidth = (bContested || Index < FilledSegments) ? Thin * 1.18f : Thin * 0.78f;
			HUD.DrawLine(P0.X, P0.Y, P1.X, P1.Y, Color, SegmentWidth);
		}

		// Clear A badge above the far edge of the ring so it never sits on top of the members inside.
		const float BadgeRadius = 15.0f * Scale;
		FVector2D BadgeCenter(Points[StartIndex].X, Points[StartIndex].Y - BadgeRadius - 12.0f * Scale);
		BadgeCenter.X = FMath::Clamp(BadgeCenter.X, BadgeRadius + 4.0f, Width - BadgeRadius - 4.0f);
		BadgeCenter.Y = FMath::Clamp(BadgeCenter.Y, Height * 0.142f + BadgeRadius, Height - BadgeRadius - 4.0f);
		const int32 Strips = 12;
		const float StripH = 2.0f * BadgeRadius / Strips;
		for (int32 Index = 0; Index < Strips; ++Index)
		{
			const float T = (Index + 0.5f) / Strips;
			const float HalfW = BadgeRadius * (1.0f - FMath::Abs(T * 2.0f - 1.0f));
			HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.94f), BadgeCenter.X - HalfW, BadgeCenter.Y - BadgeRadius + T * 2.0f * BadgeRadius - StripH * 0.5f, HalfW * 2.0f, StripH + 0.5f);
		}
		const FVector2D Tips[4] = {
			BadgeCenter + FVector2D(0.0, -BadgeRadius),
			BadgeCenter + FVector2D(BadgeRadius, 0.0),
			BadgeCenter + FVector2D(0.0, BadgeRadius),
			BadgeCenter + FVector2D(-BadgeRadius, 0.0)
		};
		const FLinearColor Accent = CaptureOwnerAccent(Snapshot);
		for (int32 Index = 0; Index < 4; ++Index)
		{
			HUD.DrawLine(Tips[Index].X, Tips[Index].Y, Tips[(Index + 1) % 4].X, Tips[(Index + 1) % 4].Y, Dark, 7.0f * Scale);
		}
		for (int32 Index = 0; Index < 4; ++Index)
		{
			FLinearColor EdgeColor = Accent;
			if (bContested) { EdgeColor = (Index % 2 == 0) ? FriendlyLine : EnemyLine; }
			EdgeColor.A = 0.98f;
			HUD.DrawLine(Tips[Index].X, Tips[Index].Y, Tips[(Index + 1) % 4].X, Tips[(Index + 1) % 4].Y, EdgeColor, 3.2f * Scale);
		}
		const float LetterScale = 0.90f * Scale;
		float LetterW = 0.0f, LetterH = 0.0f;
		HUD.GetTextSize(TEXT("A"), LetterW, LetterH, Font, LetterScale);
		HUD.DrawText(TEXT("A"), FLinearColor(0.98f, 1.0f, 1.0f, 1.0f), BadgeCenter.X - LetterW * 0.5f, BadgeCenter.Y - LetterH * 0.5f, Font, LetterScale);

		const FString ShortStatus = Snapshot.bCampaignEnabled ? CampaignRelayBadgeStatus(Snapshot) : DescribeCaptureShortStatus(Snapshot);
		if (!ShortStatus.IsEmpty())
		{
			const float ChipScale = 0.72f * Scale;
			float ChipTextW = 0.0f, ChipTextH = 0.0f;
			HUD.GetTextSize(ShortStatus, ChipTextW, ChipTextH, Font, ChipScale);
			const float ChipPadX = 7.0f * Scale;
			const float ChipPadY = 3.0f * Scale;
			const float ChipLead = (bContested ? 8.0f : 4.0f) * Scale;
			const float ChipW = ChipTextW + ChipLead + 2.0f * ChipPadX;
			const float ChipH = ChipTextH + 2.0f * ChipPadY;
			float ChipX = BadgeCenter.X + BadgeRadius + 6.0f * Scale;
			if (ChipX + ChipW > Width - 6.0f)
			{
				ChipX = FMath::Max(6.0f, BadgeCenter.X - BadgeRadius - 6.0f - ChipW);
			}
			const float ChipY = FMath::Clamp(BadgeCenter.Y - ChipH * 0.5f, 4.0f, Height - ChipH - 4.0f);
			HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.86f), ChipX, ChipY, ChipW, ChipH);
			if (bContested)
			{
				HUD.DrawRect(FLinearColor(FriendlyLine.R, FriendlyLine.G, FriendlyLine.B, 0.98f), ChipX, ChipY, 4.0f * Scale, ChipH);
				HUD.DrawRect(FLinearColor(EnemyLine.R, EnemyLine.G, EnemyLine.B, 0.98f), ChipX + 4.0f * Scale, ChipY, 4.0f * Scale, ChipH);
				HUD.DrawRect(FLinearColor(1.0f, 0.82f, 0.32f, 0.90f), ChipX, ChipY, ChipW, 1.5f * Scale);
			}
			else
			{
				HUD.DrawRect(Accent, ChipX, ChipY, 4.0f * Scale, ChipH);
				HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.55f), ChipX, ChipY, ChipW, 1.5f * Scale);
			}
			const FLinearColor ChipTextColor = bContested ? FLinearColor(1.0f, 0.90f, 0.58f, 1.0f) : FLinearColor(0.94f, 0.98f, 1.0f, 0.98f);
			HUD.DrawText(ShortStatus, ChipTextColor, ChipX + ChipLead + ChipPadX, ChipY + ChipPadY, Font, ChipScale);
		}
	}

	void DrawCaptureScoreboard(AHUD& HUD, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		FLinearColor StatusColor;
		const FString StatusText = DescribeCaptureStatus(Snapshot, StatusColor);
		const float Goal = FMath::Max(0.01f, Snapshot.CaptureGoalScore);
		const float FriendPct = FMath::Clamp(Snapshot.FriendlyScore / Goal, 0.0f, 1.0f);
		const float EnemyPct = FMath::Clamp(Snapshot.EnemyScore / Goal, 0.0f, 1.0f);
		const FString FriendScoreText = FString::Printf(TEXT("%.1f"), Snapshot.FriendlyScore);
		const FString EnemyScoreText = FString::Printf(TEXT("%.1f"), Snapshot.EnemyScore);
		const FString GoalText = FString::Printf(TEXT("/ %s"), *FormatCapturePoints(Goal));
		const FString TimerText = FormatMatchClock(Snapshot.MatchTimeRemaining);

		FString WarnText;
		FLinearColor WarnColor(1.0f, 0.78f, 0.30f, 1.0f);
		if (Snapshot.Outcome == ERTSCombatOutcome::Ongoing)
		{
			const float FriendlyRemain = Goal - Snapshot.FriendlyScore;
			const float EnemyRemain = Goal - Snapshot.EnemyScore;
			const float NearThreshold = 5.0f;
			if (EnemyRemain > 0.0f && EnemyRemain <= NearThreshold + 0.001f)
			{
				WarnText = FString::Printf(TEXT("红方还差 %s 分 · 进入 A 区可阻止得分"), *FormatCapturePoints(EnemyRemain));
				WarnColor = FLinearColor(1.0f, 0.56f, 0.24f, 1.0f);
			}
			else if (FriendlyRemain > 0.0f && FriendlyRemain <= NearThreshold + 0.001f)
			{
				WarnText = FString::Printf(TEXT("蓝方还差 %s 分 · 守住 A 区即可获胜"), *FormatCapturePoints(FriendlyRemain));
				WarnColor = FLinearColor(0.50f, 0.94f, 1.0f, 1.0f);
			}
			if (!Snapshot.bBufferActive && Snapshot.MatchTimeRemaining <= 15.0f + 0.001f)
			{
				const FString TimeWarn = FString::Printf(TEXT("时间仅剩 %d 秒"), FMath::Clamp(FMath::CeilToInt(Snapshot.MatchTimeRemaining - 0.01f), 0, 999));
				if (WarnText.IsEmpty())
				{
					WarnText = TimeWarn;
					WarnColor = FLinearColor(1.0f, 0.78f, 0.30f, 1.0f);
				}
				else
				{
					WarnText += FString::Printf(TEXT(" · %s"), *TimeWarn);
				}
			}
		}

		const auto Measure = [&HUD, Font](const FString& Text, float TextScale) -> FVector2D
		{
			float W = 0.0f, H = 0.0f;
			HUD.GetTextSize(Text, W, H, Font, TextScale);
			return FVector2D(W, H);
		};
		const float SmallScale = 0.78f;
		const float BigScale = 1.30f;
		const float BaseStatusScale = 0.92f;
		const float BaseWarnScale = 0.82f;
		float S = FMath::Clamp(Height / 1050.0f, 0.72f, 1.35f);
		float BW = 0.0f, Y = 0.0f, TotalH = 0.0f, PadY = 0.0f, MainH = 0.0f, SideW = 0.0f, CenterW = 0.0f, PadX = 0.0f;
		float StatusScale = BaseStatusScale, WarnScale = BaseWarnScale;
		FVector2D FriendLabelSize, EnemyLabelSize, FriendScoreSize, EnemyScoreSize, GoalSize, CenterTitleSize, TimerSize, StatusSize, WarnSize;
		for (int32 Pass = 0; Pass < 2; ++Pass)
		{
			PadY = 8.0f * S;
			PadX = 14.0f * S;
			BW = FMath::Min(780.0f * S, Width * 0.52f);
			SideW = BW * 0.30f;
			CenterW = BW - SideW * 2.0f;
			FriendLabelSize = Measure(TEXT("蓝方"), SmallScale * S);
			EnemyLabelSize = Measure(TEXT("红方"), SmallScale * S);
			FriendScoreSize = Measure(FriendScoreText, BigScale * S);
			EnemyScoreSize = Measure(EnemyScoreText, BigScale * S);
			GoalSize = Measure(GoalText, SmallScale * S);
			CenterTitleSize = Measure(TEXT("A 中继站"), SmallScale * S);
			TimerSize = Measure(TimerText, BigScale * S);
			StatusScale = BaseStatusScale * S;
			StatusSize = Measure(StatusText, StatusScale);
			const float MaxTextW = FMath::Max(40.0f, BW - 24.0f * S);
			if (StatusSize.X > MaxTextW)
			{
				StatusScale *= MaxTextW / StatusSize.X;
				StatusSize = Measure(StatusText, StatusScale);
			}
			WarnScale = BaseWarnScale * S;
			WarnSize = WarnText.IsEmpty() ? FVector2D::ZeroVector : Measure(WarnText, WarnScale);
			if (!WarnText.IsEmpty() && WarnSize.X > MaxTextW)
			{
				WarnScale *= MaxTextW / WarnSize.X;
				WarnSize = Measure(WarnText, WarnScale);
			}
			const float SideBlockH = FriendScoreSize.Y + 4.0f * S + 5.0f * S;
			const float CenterBlockH = CenterTitleSize.Y + 2.0f * S + TimerSize.Y;
			MainH = FMath::Max(SideBlockH, CenterBlockH);
			TotalH = PadY * 2.0f + MainH + 6.0f * S + StatusSize.Y + (WarnText.IsEmpty() ? 0.0f : 4.0f * S + WarnSize.Y);
			Y = 8.0f * S;
			const float MaxBottom = Height * 0.135f - 2.0f;
			if (Pass == 0 && Y + TotalH > MaxBottom && TotalH > 1.0f)
			{
				S *= FMath::Clamp(MaxBottom / (Y + TotalH), 0.35f, 1.0f);
			}
		}

		const float X = (Width - BW) * 0.5f;
		HUD.DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.35f), X + 2.0f * S, Y + 3.0f * S, BW, TotalH);
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.92f), X, Y, BW, TotalH);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.05f), X + SideW, Y, CenterW, TotalH);
		const float TopLine = 2.5f * S;
		const FLinearColor FriendlyLine = CaptureFriendlyColor();
		const FLinearColor EnemyLine = CaptureEnemyColor();
		HUD.DrawRect(FLinearColor(FriendlyLine.R, FriendlyLine.G, FriendlyLine.B, 0.95f), X, Y, SideW, TopLine);
		HUD.DrawRect(FLinearColor(0.78f, 0.90f, 0.96f, 0.50f), X + SideW, Y, CenterW, TopLine);
		HUD.DrawRect(FLinearColor(EnemyLine.R, EnemyLine.G, EnemyLine.B, 0.95f), X + SideW + CenterW, Y, SideW, TopLine);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.14f), X, Y + TotalH - 1.5f * S, BW, 1.5f * S);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.13f), X + SideW, Y + 6.0f * S, 1.0f * S, TotalH - 12.0f * S);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.13f), X + SideW + CenterW, Y + 6.0f * S, 1.0f * S, TotalH - 12.0f * S);

		const float RowTop = Y + PadY;
		const float BigBaseline = RowTop + FriendScoreSize.Y;
		{
			const float ContentW = FriendLabelSize.X + 8.0f * S + FriendScoreSize.X + 6.0f * S + GoalSize.X;
			float CursorX = X + FMath::Max(PadX, (SideW - ContentW) * 0.5f);
			HUD.DrawText(TEXT("蓝方"), FLinearColor(0.56f, 0.90f, 1.0f, 0.98f), CursorX, BigBaseline - FriendLabelSize.Y - 1.5f * S, Font, SmallScale * S);
			CursorX += FriendLabelSize.X + 8.0f * S;
			HUD.DrawText(FriendScoreText, FLinearColor(0.92f, 0.99f, 1.0f, 1.0f), CursorX, RowTop, Font, BigScale * S);
			CursorX += FriendScoreSize.X + 6.0f * S;
			HUD.DrawText(GoalText, FLinearColor(0.70f, 0.84f, 0.92f, 0.92f), CursorX, BigBaseline - GoalSize.Y - 2.0f * S, Font, SmallScale * S);
			const float BarX = X + PadX;
			const float BarW = SideW - PadX * 2.0f;
			const float BarY = RowTop + FriendScoreSize.Y + 4.0f * S;
			HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.12f), BarX, BarY, BarW, 5.0f * S);
			DrawCaptureGradientBar(HUD, BarX, BarY, BarW, 5.0f * S, FriendPct, true);
		}
		{
			const float RightX = X + SideW + CenterW;
			const float ContentW = EnemyLabelSize.X + 8.0f * S + EnemyScoreSize.X + 6.0f * S + GoalSize.X;
			float CursorX = RightX + FMath::Max(PadX, (SideW - ContentW) * 0.5f);
			HUD.DrawText(TEXT("红方"), FLinearColor(1.0f, 0.72f, 0.56f, 0.98f), CursorX, BigBaseline - EnemyLabelSize.Y - 1.5f * S, Font, SmallScale * S);
			CursorX += EnemyLabelSize.X + 8.0f * S;
			HUD.DrawText(EnemyScoreText, FLinearColor(1.0f, 0.94f, 0.90f, 1.0f), CursorX, RowTop, Font, BigScale * S);
			CursorX += EnemyScoreSize.X + 6.0f * S;
			HUD.DrawText(GoalText, FLinearColor(0.92f, 0.82f, 0.78f, 0.92f), CursorX, BigBaseline - GoalSize.Y - 2.0f * S, Font, SmallScale * S);
			const float BarX = RightX + PadX;
			const float BarW = SideW - PadX * 2.0f;
			const float BarY = RowTop + EnemyScoreSize.Y + 4.0f * S;
			HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.12f), BarX, BarY, BarW, 5.0f * S);
			DrawCaptureGradientBar(HUD, BarX, BarY, BarW, 5.0f * S, EnemyPct, false);
		}
		{
			const float CenterMid = X + SideW + CenterW * 0.5f;
			const float CenterBlockH = CenterTitleSize.Y + 2.0f * S + TimerSize.Y;
			const float CenterTop = RowTop + FMath::Max(0.0f, (MainH - CenterBlockH) * 0.5f);
			HUD.DrawText(TEXT("A 中继站"), FLinearColor(0.90f, 1.0f, 0.97f, 0.98f), CenterMid - CenterTitleSize.X * 0.5f, CenterTop, Font, SmallScale * S);
			FLinearColor TimerColor(0.97f, 0.99f, 1.0f, 1.0f);
			if (Snapshot.Outcome == ERTSCombatOutcome::Ongoing && !Snapshot.bBufferActive && Snapshot.MatchTimeRemaining <= 15.0f + 0.001f)
			{
				const float Pulse = 0.62f + 0.38f * (0.5f + 0.5f * FMath::Sin(Snapshot.ElapsedSeconds * 7.0f));
				TimerColor = FLinearColor(1.0f, 0.74f, 0.28f, Pulse);
			}
			const float TimerY = CenterTop + CenterTitleSize.Y + 2.0f * S;
			HUD.DrawText(TimerText, FLinearColor(0.0f, 0.0f, 0.0f, 0.65f), CenterMid - TimerSize.X * 0.5f + 1.5f * S, TimerY + 1.5f * S, Font, BigScale * S);
			HUD.DrawText(TimerText, TimerColor, CenterMid - TimerSize.X * 0.5f, TimerY, Font, BigScale * S);
		}
		const float StatusY = Y + PadY + MainH + 6.0f * S;
		const float StatusX = (Width - StatusSize.X) * 0.5f;
		HUD.DrawText(StatusText, StatusColor, StatusX, StatusY, Font, StatusScale);
		if (Snapshot.bCaptureContested && Snapshot.Outcome == ERTSCombatOutcome::Ongoing)
		{
			const float Mark = 6.0f * S;
			const float MarkY = StatusY + (StatusSize.Y - Mark) * 0.5f;
			const FLinearColor FM = CaptureFriendlyBright();
			const FLinearColor EM = CaptureEnemyColor();
			HUD.DrawRect(FLinearColor(FM.R, FM.G, FM.B, 0.98f), StatusX - Mark - 7.0f * S, MarkY, Mark, Mark);
			HUD.DrawRect(FLinearColor(EM.R, EM.G, EM.B, 0.98f), StatusX + StatusSize.X + 7.0f * S, MarkY, Mark, Mark);
		}
		if (!WarnText.IsEmpty())
		{
			const float WarnY = StatusY + StatusSize.Y + 4.0f * S;
			const float Pulse = 0.68f + 0.32f * (0.5f + 0.5f * FMath::Sin(Snapshot.ElapsedSeconds * 7.0f));
			FLinearColor DrawWarn = WarnColor;
			DrawWarn.A = WarnColor.A * Pulse;
			HUD.DrawText(WarnText, DrawWarn, (Width - WarnSize.X) * 0.5f, WarnY, Font, WarnScale);
		}
	}
}

void RTSSelectionHUD::DrawRing(AHUD& HUD, const APlayerController& Player, const AActor& Actor)
{
	EnsureFogLayerDrawn(HUD);
	constexpr int32 Segments = 28;
	const FBox Bounds = Actor.GetComponentsBoundingBox(true);
	if (!Bounds.IsValid)
	{
		return;
	}
	const FVector Extent = Bounds.GetExtent();
	const double Radius = FMath::Clamp(FMath::Max(Extent.X, Extent.Y) + 20.0, 55.0, 240.0);
	const FVector Base(Bounds.GetCenter().X, Bounds.GetCenter().Y, Bounds.Min.Z + 8.0);
	FVector2D Points[Segments];
	for (int32 Index = 0; Index < Segments; ++Index)
	{
		const double Angle = 2.0 * PI * Index / Segments;
		if (!Player.ProjectWorldLocationToScreen(Base + Radius * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0), Points[Index]))
		{
			return;
		}
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const FVector2D& A = Points[Index];
			const FVector2D& B = Points[(Index + 1) % Segments];
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Ink : Mint, Pass == 0 ? 5.0f : 2.5f);
		}
	}
}

void RTSSelectionHUD::DrawMarquee(AHUD& HUD, const FBox2D& Box)
{
	EnsureFogLayerDrawn(HUD);
	const FVector2D Size = Box.GetSize();
	HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.15f), Box.Min.X, Box.Min.Y, Size.X, Size.Y);
	HUD.DrawLine(Box.Min.X, Box.Min.Y, Box.Max.X, Box.Min.Y, Mint, 2.0f);
	HUD.DrawLine(Box.Max.X, Box.Min.Y, Box.Max.X, Box.Max.Y, Mint, 2.0f);
	HUD.DrawLine(Box.Max.X, Box.Max.Y, Box.Min.X, Box.Max.Y, Mint, 2.0f);
	HUD.DrawLine(Box.Min.X, Box.Max.Y, Box.Min.X, Box.Min.Y, Mint, 2.0f);
}

void RTSSelectionHUD::DrawCount(AHUD& HUD, int32 Groups, int32 Members, int32 Height)
{
	EnsureFogLayerDrawn(HUD);
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Height <= 0)
	{
		return;
	}
	const FString Label = FText::Format(NSLOCTEXT("RTSSelection", "Count", "已选  {0} 队  ·  {1} 人"), Groups, Members).ToString();
	const float Scale = FMath::Clamp(Height / 740.0f, 0.95f, 1.8f);
	float TextW = 0.0f, TextH = 0.0f;
	HUD.GetTextSize(Label, TextW, TextH, Font, Scale);
	const float X = 18.0f * Scale;
	const float Y = 18.0f * Scale;
	const float Padding = 13.0f * Scale;
	HUD.DrawRect(Ink, X, Y, TextW + 2.0f * Padding, TextH + 18.0f * Scale);
	HUD.DrawRect(Groups > 0 ? Mint : FLinearColor(0.42f, 0.61f, 0.70f), X, Y, 3.0f * Scale, TextH + 18.0f * Scale);
	HUD.DrawText(Label, FLinearColor::White, X + Padding, Y + 8.0f * Scale, Font, Scale);
}

void RTSSelectionHUD::DrawOrderMarker(AHUD& HUD, const APlayerController& Player, const FVector& WorldLocation, float Alpha, float Age, const FString& Label)
{
	EnsureFogLayerDrawn(HUD);
	FString SafeLabel = Label;
	if (!SafeLabel.IsEmpty())
	{
		const FHudFogInfo& Fog = GetHudFogInfo(&Player);
		if (Fog.bActive && Fog.Simulation)
		{
			const FRTSCombatSnapshot Snap = Fog.Simulation->GetSnapshot();
			for (const FRTSCombatUnitSnapshot& Unit : Snap.Units)
			{
				if (Unit.Faction != ERTSCombatFaction::Enemy || Fog.VisibleEnemyKeys.Contains(Unit.UnitKey))
				{
					continue;
				}
				const FString ShortKey = ShortCombatKey(Unit.UnitKey);
				if (!ShortKey.IsEmpty() && SafeLabel.Contains(ShortKey))
				{
					SafeLabel.ReplaceInline(*ShortKey, TEXT("失联目标"));
				}
			}
		}
	}
	constexpr int32 Segments = 36;
	const FLinearColor Accent(0.30f, 1.0f, 0.80f, Alpha);
	const FLinearColor Dark(Ink.R, Ink.G, Ink.B, Ink.A * Alpha);
	const FVector Base = WorldLocation + FVector(0.0, 0.0, 6.0);
	const float Pop = FMath::Clamp(Age / 0.12f, 0.0f, 1.0f);
	const double Radius = FMath::Lerp(62.0, 108.0, static_cast<double>(Pop));
	FVector2D Ring[Segments];
	for (int32 Index = 0; Index < Segments; ++Index)
	{
		const double Angle = 2.0 * PI * Index / Segments;
		if (!Player.ProjectWorldLocationToScreen(Base + Radius * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0), Ring[Index]))
		{
			return;
		}
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const FVector2D& A = Ring[Index];
			const FVector2D& B = Ring[(Index + 1) % Segments];
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Dark : Accent, Pass == 0 ? 7.0f : 3.0f);
		}
	}
	// Quick expanding ripple confirms the fresh click without staying busy.
	if (Age < 0.42f)
	{
		const float RippleAlpha = FMath::Clamp(1.0f - Age / 0.42f, 0.0f, 1.0f) * Alpha;
		const double Ripple = 112.0 + 115.0 * static_cast<double>(Age) / 0.42;
		FVector2D RippleRing[Segments];
		bool bRipple = true;
		for (int32 Index = 0; Index < Segments && bRipple; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			bRipple = Player.ProjectWorldLocationToScreen(Base + Ripple * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0), RippleRing[Index]);
		}
		if (bRipple)
		{
			const FLinearColor RippleColor(Accent.R, Accent.G, Accent.B, RippleAlpha);
			for (int32 Index = 0; Index < Segments; ++Index)
			{
				const FVector2D& A = RippleRing[Index];
				const FVector2D& B = RippleRing[(Index + 1) % Segments];
				HUD.DrawLine(A.X, A.Y, B.X, B.Y, RippleColor, 2.0f);
			}
		}
	}
	FVector2D Center;
	if (!Player.ProjectWorldLocationToScreen(Base, Center))
	{
		return;
	}
	// Center cross and a short vertical pin make the landing point readable from the RTS camera.
	HUD.DrawLine(Center.X - 18.0f, Center.Y, Center.X + 18.0f, Center.Y, Dark, 6.0f);
	HUD.DrawLine(Center.X, Center.Y - 18.0f, Center.X, Center.Y + 18.0f, Dark, 6.0f);
	HUD.DrawLine(Center.X - 18.0f, Center.Y, Center.X + 18.0f, Center.Y, Accent, 3.0f);
	HUD.DrawLine(Center.X, Center.Y - 18.0f, Center.X, Center.Y + 18.0f, Accent, 3.0f);
	FVector2D Top;
	if (Player.ProjectWorldLocationToScreen(Base + FVector(0.0, 0.0, 185.0), Top))
	{
		HUD.DrawLine(Center.X, Center.Y, Top.X, Top.Y, Dark, 7.0f);
		HUD.DrawLine(Center.X, Center.Y, Top.X, Top.Y, Accent, 3.0f);
		const float Diamond = 11.0f;
		const FVector2D Tips[4] = {FVector2D(Top.X, Top.Y - Diamond), FVector2D(Top.X + Diamond, Top.Y), FVector2D(Top.X, Top.Y + Diamond), FVector2D(Top.X - Diamond, Top.Y)};
		for (int32 Pass = 0; Pass < 2; ++Pass)
		{
			for (int32 Index = 0; Index < 4; ++Index)
			{
				const FVector2D& A = Tips[Index];
				const FVector2D& B = Tips[(Index + 1) % 4];
				HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Dark : Accent, Pass == 0 ? 6.0f : 2.5f);
			}
		}
	}
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	int32 Width = 0, Height = 0;
	Player.GetViewportSize(Width, Height);
	if (Font && !SafeLabel.IsEmpty() && Width > 0 && Height > 0)
	{
		const float Scale = FMath::Clamp(Height / 1050.0f, 0.8f, 1.35f);
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(SafeLabel, TextW, TextH, Font, Scale);
		const float X = Center.X - TextW * 0.5f;
		const float Y = Center.Y + 26.0f * Scale;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.80f * Alpha), X - 8.0f * Scale, Y - 3.0f * Scale, TextW + 16.0f * Scale, TextH + 6.0f * Scale);
		HUD.DrawText(SafeLabel, FLinearColor(1.0f, 1.0f, 1.0f, Alpha), X, Y, Font, Scale);
	}
}

void RTSSelectionHUD::DrawInvalidMarker(AHUD& HUD, const FVector2D& ScreenPosition, float Alpha, float Age)
{
	EnsureFogLayerDrawn(HUD);
	const FLinearColor Accent(1.0f, 0.24f, 0.18f, Alpha);
	const FLinearColor Dark(Ink.R, Ink.G, Ink.B, Ink.A * Alpha);
	const float Grow = FMath::Clamp(Age * 36.0f, 0.0f, 5.0f);
	const float Arm = 13.0f + Grow;
	const float RingRadius = 25.0f + Grow;
	constexpr int32 Segments = 24;
	FVector2D Ring[Segments];
	for (int32 Index = 0; Index < Segments; ++Index)
	{
		const double Angle = 2.0 * PI * Index / Segments;
		Ring[Index] = ScreenPosition + FVector2D(FMath::Cos(Angle), FMath::Sin(Angle)) * RingRadius;
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const FVector2D& A = Ring[Index];
			const FVector2D& B = Ring[(Index + 1) % Segments];
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Dark : Accent, Pass == 0 ? 6.0f : 2.5f);
		}
		HUD.DrawLine(ScreenPosition.X - Arm, ScreenPosition.Y - Arm, ScreenPosition.X + Arm, ScreenPosition.Y + Arm, Pass == 0 ? Dark : Accent, Pass == 0 ? 7.0f : 3.0f);
		HUD.DrawLine(ScreenPosition.X - Arm, ScreenPosition.Y + Arm, ScreenPosition.X + Arm, ScreenPosition.Y - Arm, Pass == 0 ? Dark : Accent, Pass == 0 ? 7.0f : 3.0f);
	}
}

void RTSSelectionHUD::DrawOrderNotice(AHUD& HUD, const FString& Label, const FLinearColor& Accent, float Alpha, int32 Width, int32 Height)
{
	EnsureFogLayerDrawn(HUD);
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Width <= 0 || Height <= 0 || Label.IsEmpty())
	{
		return;
	}
	const float Scale = FMath::Clamp(Height / 760.0f, 0.95f, 1.8f);
	float TextW = 0.0f, TextH = 0.0f;
	HUD.GetTextSize(Label, TextW, TextH, Font, Scale);
	const float PadX = 18.0f * Scale;
	const float PadY = 11.0f * Scale;
	const float PanelW = TextW + 2.0f * PadX;
	const float PanelH = TextH + 2.0f * PadY;
	const float X = (Width - PanelW) * 0.5f;
	const float Y = Height * 0.83f - PanelH * 0.5f;
	FLinearColor Bar = Accent;
	Bar.A = Alpha;
	HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, Ink.A * Alpha), X, Y, PanelW, PanelH);
	HUD.DrawRect(Bar, X, Y, PanelW, 2.5f * Scale);
	HUD.DrawRect(Bar, X, Y, 4.0f * Scale, PanelH);
	HUD.DrawText(Label, FLinearColor(1.0f, 1.0f, 1.0f, Alpha), X + PadX, Y + PadY, Font, Scale);
}

void RTSSelectionHUD::DrawTacticalBar(AHUD& HUD, const FString& FormationLabel, int32 BoundSlots, int32 Width, int32 Height)
{
	EnsureFogLayerDrawn(HUD);
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Width <= 0 || Height <= 0 || FormationLabel.IsEmpty())
	{
		return;
	}
	const float Scale = FMath::Clamp(Height / 1250.0f, 0.78f, 1.25f);
	FString Primary = FString::Printf(TEXT("队形  %s  ·  F 切换  ·  X 停止/解除保持  ·  H 保持原地  ·  Tab 轮换友队"), *FormationLabel);
	if (BoundSlots > 0)
	{
		Primary += FString::Printf(TEXT("  ·  编组 %d/9"), BoundSlots);
	}
	const FString Secondary = TEXT("右键 移动/点敌优先攻击  ·  A+左键 攻击移动（右键取消）  ·  Shift 追加  ·  C 掩体  ·  R 撤退");
	const FString Tertiary = TEXT("WASD 镜头  ·  Ctrl+1~9 编组  ·  1~9 召回");
	float PrimaryW = 0.0f, PrimaryH = 0.0f, SecondaryW = 0.0f, SecondaryH = 0.0f, TertiaryW = 0.0f, TertiaryH = 0.0f;
	HUD.GetTextSize(Primary, PrimaryW, PrimaryH, Font, Scale);
	HUD.GetTextSize(Secondary, SecondaryW, SecondaryH, Font, Scale);
	HUD.GetTextSize(Tertiary, TertiaryW, TertiaryH, Font, Scale);
	const float PadX = 15.0f * Scale;
	const float PadY = 9.0f * Scale;
	const float Gap = 3.0f * Scale;
	const float PanelW = FMath::Max(PrimaryW, FMath::Max(SecondaryW, TertiaryW)) + 2.0f * PadX;
	const float PanelH = PrimaryH + SecondaryH + TertiaryH + 2.0f * Gap + 2.0f * PadY;
	const float X = 16.0f * Scale;
	const float Y = Height - 14.0f * Scale - PanelH;
	HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.80f), X, Y, PanelW, PanelH);
	HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.90f), X, Y, 3.0f * Scale, PanelH);
	HUD.DrawText(Primary, FLinearColor(0.93f, 1.0f, 0.97f, 0.98f), X + PadX, Y + PadY, Font, Scale);
	HUD.DrawText(Secondary, FLinearColor(0.80f, 0.89f, 0.93f, 0.96f), X + PadX, Y + PadY + PrimaryH + Gap, Font, Scale);
	HUD.DrawText(Tertiary, FLinearColor(0.70f, 0.80f, 0.86f, 0.92f), X + PadX, Y + PadY + PrimaryH + SecondaryH + 2.0f * Gap, Font, Scale);
}

void RTSSelectionHUD::DrawOrderQueueHUD(AHUD& HUD, const APlayerController& Player, const TArray<FName>& SelectedGroups, int32 Width, int32 Height)
{
	EnsureFogLayerDrawn(HUD);
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	UWorld* World = Player.GetWorld();
	if (!Font || !World || Width <= 0 || Height <= 0)
	{
		return;
	}
	const URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!Movement)
	{
		return;
	}
	GQueuePanelRect = FBox2D(ForceInit);
	const URTSCombatSimulation* Combat = World->GetSubsystem<URTSCombatSimulation>();
	const bool bCombatStarted = Combat && Combat->IsScenarioStarted();
	FRTSCombatSnapshot CombatSnapshot;
	if (bCombatStarted)
	{
		CombatSnapshot = Combat->GetSnapshot();
	}
	const FHudFogInfo& Fog = GetHudFogInfo(&Player);

	struct FQueueRow
	{
		FString Text;
		FLinearColor Color;
		FLinearColor Swatch;
	};
	TArray<FQueueRow> Rows;
	Rows.Add({TEXT("指令队列  ·  Shift追加  ·  H保持  ·  X解除"), FLinearColor(0.86f, 0.97f, 1.0f, 0.98f), Mint});

	struct FWorldOrder
	{
		int32 Number = 0;
		bool bActive = false;
		bool bHolding = false;
		FRTSSquadOrder Order;
		FVector Origin = FVector::ZeroVector;
		FLinearColor Color = FLinearColor::White;
	};
	TArray<FWorldOrder> WorldOrders;

	const auto ComputeOrigin = [&](FName Group, FVector& OutOrigin) -> bool
	{
		if (bCombatStarted)
		{
			FVector Sum = FVector::ZeroVector;
			int32 Count = 0;
			for (const FRTSCombatUnitSnapshot& Unit : CombatSnapshot.Units)
			{
				if (Unit.bAlive && Unit.GroupKey == Group)
				{
					Sum += Unit.Location;
					++Count;
				}
			}
			if (Count > 0)
			{
				OutOrigin = Sum / static_cast<double>(Count);
				return true;
			}
		}
		FVector Sum = FVector::ZeroVector;
		int32 Count = 0;
		for (const FRTSSquadMemberState& Member : Movement->GetMembers(Group))
		{
			if (const AActor* Actor = Member.Actor.Get())
			{
				Sum += Actor->GetActorLocation();
				++Count;
			}
		}
		if (Count > 0)
		{
			OutOrigin = Sum / static_cast<double>(Count);
			return true;
		}
		return false;
	};

	if (SelectedGroups.Num() == 0)
	{
		Rows.Add({TEXT("未选中队伍  ·  左键选队 / Tab 轮换友队"), FLinearColor(0.72f, 0.82f, 0.88f, 0.94f), FLinearColor(0.42f, 0.61f, 0.70f)});
	}

	for (FName Group : SelectedGroups)
	{
		const FLinearColor GroupColor = CombatGroupColor(Group, ERTSCombatFaction::Friendly);
		const FLinearColor BrightGroup = FMath::Lerp(GroupColor, FLinearColor::White, 0.42f);
		const FRTSSquadQueueSnapshot Snapshot = Movement->GetQueueSnapshot(Group);
		if (!Snapshot.bValid)
		{
			Rows.Add({FString::Printf(TEXT("%s  ·  无队列数据"), *SquadDisplayName(Group)), FLinearColor(0.72f, 0.82f, 0.88f, 0.94f), GroupColor});
			continue;
		}
		FString Header = SquadDisplayName(Group);
		if (Snapshot.bHolding)
		{
			Header += TEXT("  ·  保持原地");
		}
		else if (Snapshot.bHasActive)
		{
			Header += FString::Printf(TEXT("  ·  执行中 %.1fs"), Snapshot.ActiveElapsedSeconds);
		}
		else
		{
			Header += TEXT("  ·  空闲");
		}
		const FLinearColor HeaderColor = Snapshot.bHolding ? Mint : BrightGroup;
		Rows.Add({Header, HeaderColor, GroupColor});

		FVector Origin = FVector::ZeroVector;
		const bool bHasOrigin = ComputeOrigin(Group, Origin);
		for (int32 Index = 0; Index < Snapshot.Ordered.Num(); ++Index)
		{
			const FRTSSquadOrder& Order = Snapshot.Ordered[Index];
			const bool bActive = Snapshot.bHasActive && Index == 0;
			const bool bHolding = bActive && Snapshot.bHolding;
			const int32 Number = Index + 1;
			FString State;
			FLinearColor RowColor;
			if (bActive)
			{
				if (bHolding)
				{
					State = TEXT("保持");
					RowColor = Mint;
				}
				else
				{
					State = TEXT("执行");
					RowColor = FLinearColor(0.96f, 0.99f, 1.0f, 0.98f);
				}
			}
			else
			{
				State = TEXT("待执行");
				RowColor = FLinearColor(0.72f, 0.82f, 0.90f, 0.94f);
			}
			FString Desc;
			switch (Order.Type)
			{
			case ERTSSquadOrderType::Attack:
				if (Order.TargetUnitKey.IsNone())
				{
					Desc = TEXT("攻击（无目标）");
				}
				else if (Fog.bActive && !IsHudUnitKeyVisible(Fog, CombatSnapshot, Order.TargetUnitKey, false))
				{
					Desc = TEXT("攻击 → 目标已失联");
				}
				else
				{
					Desc = FString::Printf(TEXT("攻击 → %s"), *ShortCombatKey(Order.TargetUnitKey));
				}
				break;
			case ERTSSquadOrderType::AttackMove:
				Desc = TEXT("攻击移动 → 落点");
				break;
			case ERTSSquadOrderType::Move:
				Desc = TEXT("移动 → 落点");
				break;
			case ERTSSquadOrderType::HoldPosition:
				Desc = TEXT("保持原地");
				break;
			case ERTSSquadOrderType::Retreat:
				Desc = TEXT("撤退 → 集结点");
				break;
			case ERTSSquadOrderType::EnterBuilding:
				Desc = TEXT("进驻前哨站");
				break;
			case ERTSSquadOrderType::Stop:
				Desc = TEXT("停止");
				break;
			default:
				Desc = FString::Printf(TEXT("指令 #%d"), int32(Order.Type));
				break;
			}
			Rows.Add({FString::Printf(TEXT("#%d  %s  %s"), Number, *State, *Desc), RowColor,
				bActive ? BrightGroup : FLinearColor(0.52f, 0.64f, 0.72f, 0.86f)});
			if (bHasOrigin)
			{
				FWorldOrder Item;
				Item.Number = Number;
				Item.bActive = bActive;
				Item.bHolding = bHolding;
				Item.Order = Order;
				Item.Origin = Origin;
				Item.Color = BrightGroup;
				WorldOrders.Add(Item);
			}
		}
		if (Snapshot.Ordered.Num() == 0)
		{
			Rows.Add({TEXT("无活动/待执行指令"), FLinearColor(0.62f, 0.72f, 0.80f, 0.90f), FLinearColor(0.40f, 0.50f, 0.58f)});
		}
	}

	const float Scale = FMath::Clamp(Height / 1050.0f, 0.72f, 1.35f);
	const float TextScale = 0.72f * Scale;
	const float PadX = 12.0f * Scale;
	const float PadY = 9.0f * Scale;
	const float RowGap = 3.0f * Scale;
	const float SwatchW = 8.0f * Scale;
	const float SwatchH = 9.0f * Scale;
	const float SwatchGap = 7.0f * Scale;
	float LineH = 0.0f;
	for (const FQueueRow& Row : Rows)
	{
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Row.Text, TextW, TextH, Font, TextScale);
		LineH = FMath::Max(LineH, TextH);
	}
	const float PanelY = 16.0f * Scale;
	// Keep the queue visible in narrow/long states: clip only displayed rows (with a remaining-row count)
	// and leave room below for the map body and the bottom status panel drawn after it.
	const float BottomLimit = FMath::Max(PanelY + LineH + 2.0f * PadY, Height - TacticalMapQueueReserve(Height));
	const float MaxPanelH = FMath::Max(2.0f * PadY + LineH * 2.0f + RowGap, BottomLimit - PanelY);
	const int32 TotalRows = Rows.Num();
	auto HeightForRowCount = [&](int32 Count) -> float
	{
		return Count > 0 ? 2.0f * PadY + LineH * Count + RowGap * (Count - 1) : 2.0f * PadY;
	};
	int32 VisibleRows = TotalRows;
	if (HeightForRowCount(TotalRows) > MaxPanelH + 0.01f)
	{
		int32 Fit = 0;
		while (Fit < TotalRows && 2.0f * PadY + LineH * (Fit + 2) + RowGap * (Fit + 1) <= MaxPanelH + 0.01f)
		{
			++Fit;
		}
		VisibleRows = FMath::Clamp(Fit, 0, TotalRows);
	}
	TArray<FQueueRow> ShownRows;
	const int32 ShownCount = FMath::Min(VisibleRows, TotalRows);
	ShownRows.Reserve(ShownCount + 1);
	for (int32 Index = 0; Index < ShownCount; ++Index)
	{
		ShownRows.Add(Rows[Index]);
	}
	const int32 HiddenRows = TotalRows - ShownCount;
	if (HiddenRows > 0)
	{
		ShownRows.Add({FString::Printf(TEXT("… 剩余 %d 行（共 %d 行）"), HiddenRows, TotalRows), FLinearColor(1.0f, 0.78f, 0.36f, 0.96f), FLinearColor(1.0f, 0.66f, 0.18f)});
	}
	float MaxTextW = 0.0f;
	for (const FQueueRow& Row : ShownRows)
	{
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Row.Text, TextW, TextH, Font, TextScale);
		MaxTextW = FMath::Max(MaxTextW, TextW);
	}
	const float Edge = FMath::Min(16.0f * Scale, Width * 0.1f);
	const float MaxPanelW = FMath::Max(1.0f, Width - 2.0f * Edge);
	const float PanelW = FMath::Min(MaxTextW + SwatchW + SwatchGap + 2.0f * PadX, MaxPanelW);
	const float PanelH = HeightForRowCount(ShownRows.Num());
	const float PanelX = FMath::Max(Edge, Width - PanelW - Edge);
	if (ShownRows.Num() > 0 && PanelW > 0.0f && PanelH > 0.0f)
	{
		GQueueFrame = GFrameCounter;
		GQueueBottom = PanelY + PanelH;
		GQueuePanelRect = FBox2D(FVector2D(PanelX, PanelY), FVector2D(PanelX + PanelW, PanelY + PanelH));
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.86f), PanelX, PanelY, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.92f), PanelX, PanelY, 3.0f * Scale, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.55f), PanelX, PanelY, PanelW, 1.5f * Scale);
		float CursorY = PanelY + PadY;
		for (const FQueueRow& Row : ShownRows)
		{
			HUD.DrawRect(Row.Swatch, PanelX + PadX, CursorY + (LineH - SwatchH) * 0.5f, SwatchW, SwatchH);
			HUD.DrawText(Row.Text, Row.Color, PanelX + PadX + SwatchW + SwatchGap, CursorY, Font, TextScale);
			CursorY += LineH + RowGap;
		}
	}

	// World-space numbered order lines: active solid, pending dashed, attack target lines warm red with diamond markers.
	for (const FWorldOrder& Item : WorldOrders)
	{
		FVector Target = FVector::ZeroVector;
		bool bHasTarget = false;
		bool bTargetLine = false;
		bool bHiddenTarget = false;
		FLinearColor LineColor = Item.Color;
		FString Tag;
		switch (Item.Order.Type)
		{
		case ERTSSquadOrderType::Attack:
		{
			bTargetLine = true;
			LineColor = FLinearColor(1.0f, 0.42f, 0.30f);
			bHiddenTarget = Fog.bActive && !IsHudUnitKeyVisible(Fog, CombatSnapshot, Item.Order.TargetUnitKey, false);
			if (bCombatStarted)
			{
				for (const FRTSCombatUnitSnapshot& Unit : CombatSnapshot.Units)
				{
					if (Unit.UnitKey == Item.Order.TargetUnitKey && Unit.bAlive)
					{
						Target = Unit.Location;
						bHasTarget = true;
						break;
					}
				}
			}
			if (!bHasTarget && !Item.Order.Destination.IsNearlyZero())
			{
				Target = Item.Order.Destination;
				bHasTarget = true;
			}
			const FString TargetLabel = ShortCombatKey(Item.Order.TargetUnitKey);
			Tag = Item.bActive
				? FString::Printf(TEXT("#%d 攻击目标 %s"), Item.Number, *TargetLabel)
				: FString::Printf(TEXT("#%d 待执行·攻击 %s"), Item.Number, *TargetLabel);
			break;
		}
		case ERTSSquadOrderType::Move:
			Target = Item.Order.Destination;
			bHasTarget = true;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 移动落点"), Item.Number) : FString::Printf(TEXT("#%d 待执行·移动"), Item.Number);
			break;
		case ERTSSquadOrderType::AttackMove:
			Target = Item.Order.Destination;
			bHasTarget = true;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 攻击移动"), Item.Number) : FString::Printf(TEXT("#%d 待执行·攻击移动"), Item.Number);
			break;
		case ERTSSquadOrderType::Retreat:
			Target = Item.Order.Destination;
			bHasTarget = true;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 撤退集结点"), Item.Number) : FString::Printf(TEXT("#%d 待执行·撤退"), Item.Number);
			break;
		case ERTSSquadOrderType::HoldPosition:
			Target = Item.Origin;
			bHasTarget = true;
			LineColor = Mint;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 保持原地"), Item.Number) : FString::Printf(TEXT("#%d 待执行·保持"), Item.Number);
			break;
		default:
			break;
		}
		if (!bHasTarget || bHiddenTarget)
		{
			continue;
		}
		FVector2D OriginScreen, TargetScreen;
		if (!Player.ProjectWorldLocationToScreen(Item.Origin + FVector(0.0, 0.0, 180.0), OriginScreen)
			|| !Player.ProjectWorldLocationToScreen(Target + FVector(0.0, 0.0, bTargetLine ? 210.0 : 8.0), TargetScreen))
		{
			continue;
		}
		if (TargetScreen.X < 8.0 || TargetScreen.Y < 8.0 || TargetScreen.X > Width - 8.0 || TargetScreen.Y > Height - 8.0)
		{
			continue;
		}
		const float Alpha = Item.bActive ? 1.0f : 0.55f;
		const FLinearColor DrawColor(LineColor.R, LineColor.G, LineColor.B, Alpha);
		const FLinearColor DarkLine(Ink.R, Ink.G, Ink.B, (Item.bActive ? 0.65f : 0.35f) * Alpha);
		const float Thick = (Item.bActive ? 2.6f : 1.6f) * Scale;
		if (Item.Order.Type != ERTSSquadOrderType::HoldPosition)
		{
			if (Item.bActive)
			{
				HUD.DrawLine(OriginScreen.X, OriginScreen.Y, TargetScreen.X, TargetScreen.Y, DarkLine, Thick + 3.0f * Scale);
				HUD.DrawLine(OriginScreen.X, OriginScreen.Y, TargetScreen.X, TargetScreen.Y, DrawColor, Thick);
			}
			else
			{
				const FVector2D Delta = TargetScreen - OriginScreen;
				const double Length = Delta.Size();
				if (Length > 4.0)
				{
					const int32 Dashes = FMath::Clamp(FMath::CeilToInt(Length / (24.0 * Scale)), 2, 48);
					for (int32 Dash = 0; Dash < Dashes; Dash += 2)
					{
						const double T0 = static_cast<double>(Dash) / Dashes;
						const double T1 = FMath::Min(1.0, static_cast<double>(Dash + 1) / Dashes + 0.025);
						const FVector2D A0 = OriginScreen + Delta * T0;
						const FVector2D A1 = OriginScreen + Delta * T1;
						HUD.DrawLine(A0.X, A0.Y, A1.X, A1.Y, DarkLine, Thick + 2.0f * Scale);
						HUD.DrawLine(A0.X, A0.Y, A1.X, A1.Y, DrawColor, Thick);
					}
				}
			}
		}
		if (Item.Order.Type == ERTSSquadOrderType::HoldPosition)
		{
			const float Radius = (Item.bActive ? 13.0f : 9.0f) * Scale;
			DrawCombatRing(HUD, TargetScreen, Radius, DarkLine, 4.0f * Scale, 16);
			DrawCombatRing(HUD, TargetScreen, Radius, DrawColor, (Item.bActive ? 2.2f : 1.4f) * Scale, 16);
		}
		else if (bTargetLine)
		{
			const float Radius = (Item.bActive ? 12.0f : 9.0f) * Scale;
			const FVector2D Tips[4] = {TargetScreen + FVector2D(0.0, -Radius), TargetScreen + FVector2D(Radius, 0.0), TargetScreen + FVector2D(0.0, Radius), TargetScreen + FVector2D(-Radius, 0.0)};
			for (int32 Pass = 0; Pass < 2; ++Pass)
			{
				for (int32 Index = 0; Index < 4; ++Index)
				{
					const FVector2D& A = Tips[Index];
					const FVector2D& B = Tips[(Index + 1) % 4];
					HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? DarkLine : DrawColor, Pass == 0 ? Thick + 3.0f * Scale : Thick);
				}
			}
		}
		else
		{
			const float Radius = (Item.bActive ? 9.0f : 6.5f) * Scale;
			DrawCombatRing(HUD, TargetScreen, Radius, DarkLine, (Item.bActive ? 4.0f : 3.0f) * Scale, 12);
			DrawCombatRing(HUD, TargetScreen, Radius, DrawColor, (Item.bActive ? 1.8f : 1.2f) * Scale, 12);
		}
		const float TagScale = (Item.bActive ? 0.62f : 0.56f) * Scale;
		DrawWorldTag(HUD, Font, Tag, FVector2D(TargetScreen.X, TargetScreen.Y + 14.0f * Scale), DrawColor, TagScale, true);
	}
}

namespace
{
	// ---------- Campaign (RTS.Capture=2): chapter 01 "失联的中继站" presentation ----------
	const FLinearColor CampNavy(0.008f, 0.024f, 0.056f, 0.94f);
	const FLinearColor CampCyan(0.30f, 0.86f, 1.0f, 1.0f);
	const FLinearColor CampGold(1.0f, 0.76f, 0.34f, 1.0f);
	const FLinearColor CampMint(0.22f, 1.0f, 0.72f, 1.0f);
	const FLinearColor CampText(0.92f, 0.97f, 1.0f, 0.98f);
	const FLinearColor CampMuted(0.64f, 0.77f, 0.87f, 0.94f);
	const FLinearColor CampWarmRule(0.94f, 0.83f, 0.63f, 0.92f);
	const FLinearColor CampWarn(1.0f, 0.58f, 0.30f, 0.98f);

	FVector2D CampMeasure(AHUD& HUD, UFont* Font, const FString& Text, float Scale)
	{
		float W = 0.0f, H = 0.0f;
		HUD.GetTextSize(Text, W, H, Font, Scale);
		return FVector2D(W, H);
	}

	float CampFitScale(AHUD& HUD, UFont* Font, const FString& Text, float DesiredScale, float MaxWidth)
	{
		if (Text.IsEmpty() || MaxWidth <= 1.0f)
		{
			return DesiredScale;
		}
		float W = 0.0f, H = 0.0f;
		HUD.GetTextSize(Text, W, H, Font, DesiredScale);
		return W > MaxWidth ? DesiredScale * (MaxWidth / W) : DesiredScale;
	}

	void DrawCampFrame(AHUD& HUD, float X, float Y, float W, float H, const FLinearColor& Color, float Thickness)
	{
		HUD.DrawRect(Color, X, Y, W, Thickness);
		HUD.DrawRect(Color, X, Y + H - Thickness, W, Thickness);
		HUD.DrawRect(Color, X, Y, Thickness, H);
		HUD.DrawRect(Color, X + W - Thickness, Y, Thickness, H);
	}

	void DrawCampFilledCircle(AHUD& HUD, const FVector2D& Center, float Radius, const FLinearColor& Color, int32 Strips = 18)
	{
		if (Radius <= 0.5f) { return; }
		const float StripH = 2.0f * Radius / Strips;
		for (int32 Index = 0; Index < Strips; ++Index)
		{
			const float T = (Index + 0.5f) / Strips;
			const float HalfW = Radius * FMath::Sqrt(FMath::Max(0.0f, 1.0f - FMath::Square(T * 2.0f - 1.0f)));
			HUD.DrawRect(Color, Center.X - HalfW, Center.Y - Radius + T * 2.0f * Radius - StripH * 0.5f, HalfW * 2.0f, StripH + 0.5f);
		}
	}

	void DrawCampSignalGlyph(AHUD& HUD, const FVector2D& Center, float Radius, const FLinearColor& Color, float Thickness)
	{
		DrawCampFilledCircle(HUD, Center, FMath::Max(2.0f, Radius * 0.24f), Color, 8);
		for (int32 Ring = 1; Ring <= 3; ++Ring)
		{
			const float R = Radius * (0.62f + 0.44f * Ring);
			FLinearColor RingColor = Color;
			RingColor.A = Color.A * (1.0f - 0.2f * (Ring - 1));
			for (int32 Side = 0; Side < 2; ++Side)
			{
				const double StartDeg = Side == 0 ? -52.0 : 128.0;
				double Angle = FMath::DegreesToRadians(StartDeg);
				FVector2D Prev(Center.X + FMath::Cos(Angle) * R, Center.Y + FMath::Sin(Angle) * R);
				for (int32 Step = 1; Step <= 8; ++Step)
				{
					Angle = FMath::DegreesToRadians(StartDeg + 104.0 * Step / 8.0);
					const FVector2D Next(Center.X + FMath::Cos(Angle) * R, Center.Y + FMath::Sin(Angle) * R);
					HUD.DrawLine(Prev.X, Prev.Y, Next.X, Next.Y, RingColor, Thickness);
					Prev = Next;
				}
			}
		}
	}

	void DrawCampBar(AHUD& HUD, float X, float Y, float W, float H, float Pct, const FLinearColor& ColorA, const FLinearColor& ColorB, float Alpha)
	{
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.10f), X, Y, W, H);
		const float FillW = W * FMath::Clamp(Pct, 0.0f, 1.0f);
		if (FillW <= 0.5f)
		{
			return;
		}
		const int32 Chunks = 16;
		for (int32 Index = 0; Index < Chunks; ++Index)
		{
			const float A = W * static_cast<float>(Index) / Chunks;
			if (A >= FillW) { break; }
			const float B = FMath::Min(W * static_cast<float>(Index + 1) / Chunks, FillW);
			const float Mid = ((A + B) * 0.5f) / FMath::Max(W, 1.0f);
			FLinearColor Chunk = FMath::Lerp(ColorA, ColorB, Mid);
			Chunk.A = Alpha;
			HUD.DrawRect(Chunk, X + A, Y, B - A, H);
		}
		const float Edge = FMath::Min(3.0f, FillW);
		HUD.DrawRect(FLinearColor(ColorB.R, ColorB.G, ColorB.B, Alpha), X + FillW - Edge, Y, Edge, H);
	}

	FString CampPhaseTitle(ERTSCampaignPhase Phase)
	{
		switch (Phase)
		{
		case ERTSCampaignPhase::Briefing: return TEXT("任务简报");
		case ERTSCampaignPhase::Capture: return TEXT("占领中继站 A");
		case ERTSCampaignPhase::Defend: return TEXT("独守上传坐标");
		case ERTSCampaignPhase::Evacuate: return TEXT("南侧 E 撤离");
		case ERTSCampaignPhase::Resolved: return TEXT("行动结束");
		default: return TEXT("行动中");
		}
	}

	FLinearColor CampPhaseAccent(ERTSCampaignPhase Phase)
	{
		switch (Phase)
		{
		case ERTSCampaignPhase::Defend: return CampGold;
		case ERTSCampaignPhase::Evacuate: return CampMint;
		case ERTSCampaignPhase::Resolved: return CampMint;
		default: return CampCyan;
		}
	}

	void DrawCampaignBriefing(AHUD& HUD, UFont* Font, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height, double RealTime)
	{
		HUD.DrawRect(FLinearColor(0.004f, 0.012f, 0.032f, 0.80f), 0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
		HUD.DrawRect(FLinearColor(0.012f, 0.036f, 0.080f, 0.36f), 0.0f, Height * 0.24f, static_cast<float>(Width), Height * 0.52f);

		const float S = FMath::Clamp(Height / 900.0f, 0.80f, 1.50f);
		const float CardW = FMath::Min(Width * 0.88f, 1080.0f * S);
		const float PadX = 46.0f * S;
		const float PadY = 34.0f * S;
		const float ContentW = FMath::Max(200.0f, CardW - 2.0f * PadX);
		const float ColW = ContentW / 3.0f;
		const float CardX = (Width - CardW) * 0.5f;

		const float ChipScale = 0.62f * S;
		const float HeaderScale = 0.58f * S;
		const float SubScale = 0.60f * S;
		const float NarScale = 0.72f * S;
		const float CapScale = 0.52f * S;
		const float StageTitleScale = 0.80f * S;
		const float StageDescScale = 0.56f * S;
		const float FootScale = 0.58f * S;
		const float PromptScale = 0.84f * S;

		const FString Chapter = TEXT("章节 01");
		const FString HeaderRight = TEXT("首关 · 南岸通信线");
		const FString Title = TEXT("失联的中继站");
		const FString Subtitle = TEXT("前线行动 · 中继站链路恢复");
		const FString Narrative[3] = {
			TEXT("「风暴切断了南岸的通信。"),
			TEXT("中继站还存着最后一批失联者的坐标。"),
			TEXT("接通链路，把坐标带回来。」")
		};
		const FString StageTitles[3] = { TEXT("占领中继站"), TEXT("独守上传坐标"), TEXT("南侧 E 撤离") };
		const int32 CaptureGoalSec = FMath::Max(1, FMath::RoundToInt(CaptureFullSeconds()));
		const int32 DefendGoalSec = FMath::Max(1, FMath::RoundToInt(Snapshot.CampaignDefendGoalSeconds > 0.0f ? Snapshot.CampaignDefendGoalSeconds : 15.0f));
		const int32 EvacGoalSec = FMath::Max(1, FMath::RoundToInt(Snapshot.CampaignEvacGoalSeconds > 0.0f ? Snapshot.CampaignEvacGoalSeconds : 2.0f));
		const int32 EvacRequired = Snapshot.CampaignEvacRequired > 0 ? Snapshot.CampaignEvacRequired : 3;
		const float TimeLimit = Snapshot.MatchTimeLimit > 0.0f ? Snapshot.MatchTimeLimit : 180.0f;
		const FString StageDesc[3][2] = {
			{ TEXT("进入 A 区接管链路"), FString::Printf(TEXT("连续驻守 %d 秒完成占领"), CaptureGoalSec) },
			{ FString::Printf(TEXT("独占 A 区累计 %d 秒"), DefendGoalSec), TEXT("争夺/离圈暂停 · 丢归属重置") },
			{ FString::Printf(TEXT("至少 %d 人（不足 %d 则全员）"), EvacRequired, EvacRequired), FString::Printf(TEXT("E 区连续 %d 秒 · 撤退不计"), EvacGoalSec) }
		};
		const FString Footer = FString::Printf(TEXT("任务时限 %s  ·  简报期间时间与战斗保持冻结"), *FormatMatchClock(TimeLimit));
		const FString Prompt = TEXT("按 Enter 开始任务");

		const float TitleFit = CampFitScale(HUD, Font, Title, 1.95f * S, ContentW);
		const FVector2D ChapterSize = CampMeasure(HUD, Font, Chapter, ChipScale);
		const FVector2D HeaderSize = CampMeasure(HUD, Font, HeaderRight, HeaderScale);
		const float ChipW = ChapterSize.X + 22.0f * S;
		const float ChipH = ChapterSize.Y + 10.0f * S;
		const FVector2D TitleSize = CampMeasure(HUD, Font, Title, TitleFit);
		const FVector2D SubSize = CampMeasure(HUD, Font, Subtitle, SubScale);
		const float NarLineH = CampMeasure(HUD, Font, Narrative[1], NarScale).Y;
		const float NarGap = 7.0f * S;
		const float NarH = NarLineH * 3.0f + NarGap * 2.0f;
		const float NodeR = 20.0f * S;
		const float CapH = CampMeasure(HUD, Font, TEXT("阶段 01"), CapScale).Y;
		const float StageTitleH = CampMeasure(HUD, Font, StageTitles[0], StageTitleScale).Y;
		const float StageDescH = CampMeasure(HUD, Font, StageDesc[0][1], StageDescScale).Y;
		const float StageGap = 4.0f * S;
		const float PathH = CapH + 8.0f * S + NodeR * 2.0f + 12.0f * S + StageTitleH + 5.0f * S + StageDescH * 2.0f + StageGap;
		const FVector2D FootSize = CampMeasure(HUD, Font, Footer, FootScale);
		const FVector2D PromptSize = CampMeasure(HUD, Font, Prompt, PromptScale);
		const float PromptPadX = 28.0f * S;
		const float PromptPadY = 11.0f * S;
		const float PromptH = PromptSize.Y + 2.0f * PromptPadY;
		const float DividerH = 2.0f * S;
		const float Gap1 = 14.0f * S;
		const float Gap2 = 5.0f * S;
		const float Gap3 = 15.0f * S;
		const float Gap4 = 18.0f * S;
		const float Gap5 = 20.0f * S;
		const float Gap6 = 20.0f * S;
		const float Gap7 = 10.0f * S;
		const float HeaderH = FMath::Max(ChipH, FMath::Max(HeaderSize.Y, 24.0f * S));
		const float TotalH = PadY + HeaderH + Gap1 + TitleSize.Y + Gap2 + SubSize.Y + Gap3 + DividerH + Gap4 + NarH + Gap5 + PathH + Gap6 + FootSize.Y + Gap7 + PromptH + PadY;
		const float CardH = TotalH;
		const float CardY = FMath::Max(10.0f * S, (Height - CardH) * 0.5f);

		HUD.DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.38f), CardX + 7.0f * S, CardY + 9.0f * S, CardW, CardH);
		HUD.DrawRect(CampNavy, CardX, CardY, CardW, CardH);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.035f), CardX, CardY, CardW, 42.0f * S);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.88f), CardX, CardY, CardW, 2.5f * S);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.32f), CardX, CardY + CardH - 1.5f * S, CardW, 1.5f * S);
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.92f), CardX, CardY, 4.0f * S, CardH);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.25f), CardX + CardW - 1.5f * S, CardY + 14.0f * S, 1.5f * S, CardH - 28.0f * S);

		float CursorY = CardY + PadY;
		const float ContentX = CardX + PadX;

		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.14f), ContentX, CursorY, ChipW, ChipH);
		DrawCampFrame(HUD, ContentX, CursorY, ChipW, ChipH, FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.82f), 1.5f * S);
		HUD.DrawText(Chapter, CampGold, ContentX + 11.0f * S, CursorY + 5.0f * S, Font, ChipScale);
		const float HeaderTextX = CardX + CardW - PadX - HeaderSize.X;
		const float HeaderMidY = CursorY + HeaderH * 0.5f;
		DrawCampSignalGlyph(HUD, FVector2D(HeaderTextX - 22.0f * S, HeaderMidY), 9.0f * S, CampCyan, 1.7f * S);
		HUD.DrawText(HeaderRight, FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.92f), HeaderTextX, HeaderMidY - HeaderSize.Y * 0.5f, Font, HeaderScale);
		CursorY += HeaderH + Gap1;

		HUD.DrawText(Title, FLinearColor(0.0f, 0.0f, 0.0f, 0.55f), ContentX + 2.0f * S, CursorY + 2.5f * S, Font, TitleFit);
		HUD.DrawText(Title, CampText, ContentX, CursorY, Font, TitleFit);
		CursorY += TitleSize.Y + Gap2;
		HUD.DrawText(Subtitle, CampMuted, ContentX, CursorY, Font, SubScale);
		CursorY += SubSize.Y + Gap3;

		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.42f), ContentX, CursorY, ContentW, 1.5f * S);
		HUD.DrawRect(CampGold, ContentX, CursorY - 0.5f * S, 96.0f * S, 2.5f * S);
		HUD.DrawRect(CampGold, ContentX + ContentW - 7.0f * S, CursorY - 2.5f * S, 7.0f * S, 7.0f * S);
		CursorY += DividerH + Gap4;

		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.85f), ContentX, CursorY, 3.0f * S, NarH);
		for (int32 Line = 0; Line < 3; ++Line)
		{
			HUD.DrawText(Narrative[Line], CampText, ContentX + 18.0f * S, CursorY + Line * (NarLineH + NarGap), Font, NarScale);
		}
		CursorY += NarH + Gap5;

		const float PathTop = CursorY;
		const float NodeY = PathTop + CapH + 8.0f * S + NodeR;
		float NodeX[3];
		for (int32 Index = 0; Index < 3; ++Index)
		{
			NodeX[Index] = ContentX + ColW * (Index + 0.5f);
		}
		const FLinearColor StageAccents[3] = { CampCyan, CampGold, CampMint };
		for (int32 Link = 0; Link < 2; ++Link)
		{
			const float X0 = NodeX[Link] + NodeR + 10.0f * S;
			const float X1 = NodeX[Link + 1] - NodeR - 10.0f * S;
			if (X1 > X0)
			{
				HUD.DrawLine(X0, NodeY, X1, NodeY, FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.20f), 5.0f * S);
				const float Dash = 10.0f * S, GapDash = 7.0f * S;
				for (float X = X0; X < X1; X += Dash + GapDash)
				{
					const float EndX = FMath::Min(X + Dash, X1);
					HUD.DrawLine(X, NodeY, EndX, NodeY, FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.62f), 1.8f * S);
				}
			}
		}
		for (int32 Index = 0; Index < 3; ++Index)
		{
			const float CX = NodeX[Index];
			const FLinearColor Accent = StageAccents[Index];
			const FString Cap = FString::Printf(TEXT("阶段 %02d"), Index + 1);
			const float CapScaleFit = CampFitScale(HUD, Font, Cap, CapScale, ColW - 12.0f * S);
			const FVector2D CapSize = CampMeasure(HUD, Font, Cap, CapScaleFit);
			HUD.DrawText(Cap, FLinearColor(Accent.R, Accent.G, Accent.B, 0.88f), CX - CapSize.X * 0.5f, PathTop, Font, CapScaleFit);
			const FVector2D NodeCenter(CX, NodeY);
			DrawCampFilledCircle(HUD, NodeCenter, NodeR, FLinearColor(0.006f, 0.018f, 0.044f, 0.98f), 18);
			DrawCombatRing(HUD, NodeCenter, NodeR + 3.0f * S, FLinearColor(Accent.R, Accent.G, Accent.B, 0.30f), 4.5f * S, 28);
			DrawCombatRing(HUD, NodeCenter, NodeR, Accent, 2.6f * S, 28);
			const FString NodeLabel = FString::Printf(TEXT("%d"), Index + 1);
			const float NodeScale = 0.86f * S;
			const FVector2D NodeLabelSize = CampMeasure(HUD, Font, NodeLabel, NodeScale);
			HUD.DrawText(NodeLabel, FLinearColor::White, CX - NodeLabelSize.X * 0.5f, NodeY - NodeLabelSize.Y * 0.5f, Font, NodeScale);

			const float StageTitleFit = CampFitScale(HUD, Font, StageTitles[Index], StageTitleScale, ColW - 14.0f * S);
			const FVector2D StageTitleSize = CampMeasure(HUD, Font, StageTitles[Index], StageTitleFit);
			float StageY = NodeY + NodeR + 12.0f * S;
			HUD.DrawText(StageTitles[Index], CampText, CX - StageTitleSize.X * 0.5f, StageY, Font, StageTitleFit);
			StageY += StageTitleH + 5.0f * S;
			for (int32 Line = 0; Line < 2; ++Line)
			{
				const float DescFit = CampFitScale(HUD, Font, StageDesc[Index][Line], StageDescScale, ColW - 12.0f * S);
				const FVector2D DescSize = CampMeasure(HUD, Font, StageDesc[Index][Line], DescFit);
				const FLinearColor DescColor = Line == 1 ? CampWarmRule : CampMuted;
				HUD.DrawText(StageDesc[Index][Line], DescColor, CX - DescSize.X * 0.5f, StageY, Font, DescFit);
				StageY += StageDescH + StageGap;
			}
		}
		CursorY += PathH + Gap6;

		HUD.DrawText(Footer, CampMuted, ContentX + (ContentW - FootSize.X) * 0.5f, CursorY, Font, FootScale);
		CursorY += FootSize.Y + Gap7;
		const float Pulse = 0.72f + 0.28f * (0.5f + 0.5f * FMath::Sin(static_cast<float>(RealTime) * 3.4f));
		const float PromptW = PromptSize.X + 2.0f * PromptPadX;
		const float PromptX = ContentX + (ContentW - PromptW) * 0.5f;
		HUD.DrawRect(FLinearColor(0.11f, 0.075f, 0.025f, 0.92f), PromptX, CursorY, PromptW, PromptH);
		DrawCampFrame(HUD, PromptX, CursorY, PromptW, PromptH, FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.65f + 0.35f * Pulse), 2.0f * S);
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.9f), PromptX + 10.0f * S, CursorY + PromptH * 0.5f - 3.5f * S, 7.0f * S, 7.0f * S);
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.9f), PromptX + PromptW - 17.0f * S, CursorY + PromptH * 0.5f - 3.5f * S, 7.0f * S, 7.0f * S);
		HUD.DrawText(Prompt, FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.80f + 0.20f * Pulse), PromptX + (PromptW - PromptSize.X) * 0.5f, CursorY + PromptPadY, Font, PromptScale);
	}

	void DrawCampaignSettlement(AHUD& HUD, UFont* Font, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height, double RealTime)
	{
		HUD.DrawRect(FLinearColor(0.004f, 0.012f, 0.032f, 0.68f), 0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
		const float S = FMath::Clamp(Height / 900.0f, 0.80f, 1.50f);
		const float CardW = FMath::Min(Width * 0.86f, 900.0f * S);
		const float PadX = 46.0f * S;
		const float PadY = 32.0f * S;
		const float ContentW = FMath::Max(200.0f, CardW - 2.0f * PadX);
		const float CardX = (Width - CardW) * 0.5f;

		FString ResultTitle;
		FString ReasonLabel;
		FString CoordinateState;
		FString Story[2];
		FLinearColor Accent = CampMint;
		switch (Snapshot.CaptureEndReason)
		{
		case ERTSCaptureEndReason::CampaignEvacuated:
			ResultTitle = TEXT("行动成功");
			ReasonLabel = TEXT("撤离成功 · 最后一批坐标已带回");
			CoordinateState = TEXT("已带回");
			Story[0] = TEXT("最后一批失联者的坐标随小队登船。");
			Story[1] = TEXT("中继站重新亮起，南岸的频道里传来第一声回应。");
			Accent = CampMint;
			break;
		case ERTSCaptureEndReason::CampaignEliminated:
			ResultTitle = TEXT("行动失败");
			ReasonLabel = TEXT("全员失联 · 小队覆没");
			CoordinateState = TEXT("未能带回");
			Story[0] = TEXT("中继站的灯还亮着，但已无人能把坐标带回去。");
			Story[1] = TEXT("风暴吞没了南岸最后的频道。");
			Accent = CampWarn;
			break;
		case ERTSCaptureEndReason::CampaignTimeout:
			ResultTitle = TEXT("行动失败");
			ReasonLabel = TEXT("时限耗尽 · 风暴封锁南岸");
			CoordinateState = TEXT("未能带回");
			Story[0] = TEXT("三分钟窗口关闭，风暴切断了最后的链路。");
			Story[1] = TEXT("失联者的坐标留在中继站里，等待下一次行动。");
			Accent = FLinearColor(1.0f, 0.68f, 0.30f, 1.0f);
			break;
		default:
			if (Snapshot.Outcome == ERTSCombatOutcome::FriendlyVictory)
			{
				ResultTitle = TEXT("行动成功");
				ReasonLabel = TEXT("行动完成");
				CoordinateState = TEXT("已带回");
				Story[0] = TEXT("坐标已安全送出南岸。");
				Story[1] = TEXT("中继站的信号重新亮起。");
				Accent = CampMint;
			}
			else
			{
				ResultTitle = TEXT("行动失败");
				ReasonLabel = TEXT("行动中止");
				CoordinateState = TEXT("未能带回");
				Story[0] = TEXT("风暴重新吞没了南岸的频道。");
				Story[1] = TEXT("失联者的坐标仍留在中继站里。");
				Accent = CampWarn;
			}
			break;
		}
		const float ChipScale = 0.60f * S;
		const float TitleScale = CampFitScale(HUD, Font, ResultTitle, 1.90f * S, ContentW);
		const float ReasonScale = 0.78f * S;
		const float StatsScaleBase = 0.70f * S;
		const float StoryScale = 0.72f * S;
		const float PromptScale = 0.84f * S;
		const FString Chapter = TEXT("章节 01 · 失联的中继站");
		const FString Stats = FString::Printf(TEXT("行动用时 %s  ·  任务时限 %s  ·  失联坐标 %s"), *FormatMatchClock(Snapshot.CampaignMatchSeconds), *FormatMatchClock(Snapshot.MatchTimeLimit > 0.0f ? Snapshot.MatchTimeLimit : 180.0f), *CoordinateState);
		const FString Prompt = TEXT("按 Enter 重新部署 · 返回本关简报");
		const float StatsScale = CampFitScale(HUD, Font, Stats, StatsScaleBase, ContentW);
		const FVector2D ChipSize = CampMeasure(HUD, Font, Chapter, ChipScale);
		const FVector2D TitleSize = CampMeasure(HUD, Font, ResultTitle, TitleScale);
		const FVector2D ReasonSize = CampMeasure(HUD, Font, ReasonLabel, ReasonScale);
		const FVector2D StatsSize = CampMeasure(HUD, Font, Stats, StatsScale);
		const float StoryLineH = CampMeasure(HUD, Font, Story[1], StoryScale).Y;
		const float StoryGap = 7.0f * S;
		const float StoryH = StoryLineH * 2.0f + StoryGap;
		const FVector2D PromptSize = CampMeasure(HUD, Font, Prompt, PromptScale);
		const float PromptPadX = 28.0f * S;
		const float PromptPadY = 11.0f * S;
		const float PromptH = PromptSize.Y + 2.0f * PromptPadY;
		const float HeaderH = FMath::Max(ChipSize.Y + 10.0f * S, 24.0f * S);
		const float TotalH = PadY + HeaderH + 14.0f * S + TitleSize.Y + 8.0f * S + ReasonSize.Y + 10.0f * S + 2.0f * S + 14.0f * S + StatsSize.Y + 14.0f * S + 2.0f * S + 16.0f * S + StoryH + 20.0f * S + PromptH + PadY;
		const float CardH = TotalH;
		const float CardY = FMath::Max(10.0f * S, (Height - CardH) * 0.5f);

		HUD.DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.38f), CardX + 7.0f * S, CardY + 9.0f * S, CardW, CardH);
		HUD.DrawRect(CampNavy, CardX, CardY, CardW, CardH);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.035f), CardX, CardY, CardW, 40.0f * S);
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.90f), CardX, CardY, CardW, 2.5f * S);
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.32f), CardX, CardY + CardH - 1.5f * S, CardW, 1.5f * S);
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.92f), CardX, CardY, 4.0f * S, CardH);

		const float ContentX = CardX + PadX;
		float CursorY = CardY + PadY;
		const float ChipW = ChipSize.X + 22.0f * S;
		const float ChipH = ChipSize.Y + 10.0f * S;
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.12f), ContentX, CursorY, ChipW, ChipH);
		DrawCampFrame(HUD, ContentX, CursorY, ChipW, ChipH, FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.72f), 1.5f * S);
		HUD.DrawText(Chapter, FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.95f), ContentX + 11.0f * S, CursorY + 5.0f * S, Font, ChipScale);
		DrawCampSignalGlyph(HUD, FVector2D(CardX + CardW - PadX - 12.0f * S, CursorY + ChipH * 0.5f), 10.0f * S, Accent, 1.8f * S);
		CursorY += HeaderH + 14.0f * S;

		HUD.DrawText(ResultTitle, FLinearColor(0.0f, 0.0f, 0.0f, 0.55f), ContentX + 2.0f * S, CursorY + 2.5f * S, Font, TitleScale);
		HUD.DrawText(ResultTitle, Accent, ContentX, CursorY, Font, TitleScale);
		CursorY += TitleSize.Y + 8.0f * S;
		HUD.DrawText(ReasonLabel, CampText, ContentX, CursorY, Font, ReasonScale);
		CursorY += ReasonSize.Y + 10.0f * S;
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.45f), ContentX, CursorY, ContentW, 1.5f * S);
		HUD.DrawRect(CampGold, ContentX, CursorY - 0.5f * S, 90.0f * S, 2.5f * S);
		CursorY += 2.0f * S + 14.0f * S;
		HUD.DrawText(Stats, FLinearColor(0.86f, 0.93f, 0.98f, 0.96f), ContentX, CursorY, Font, StatsScale);
		CursorY += StatsSize.Y + 14.0f * S;
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.12f), ContentX, CursorY, ContentW, 1.0f * S);
		CursorY += 2.0f * S + 16.0f * S;
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.85f), ContentX, CursorY, 3.0f * S, StoryH);
		for (int32 Line = 0; Line < 2; ++Line)
		{
			const float Fit = CampFitScale(HUD, Font, Story[Line], StoryScale, ContentW - 18.0f * S);
			HUD.DrawText(Story[Line], CampText, ContentX + 18.0f * S, CursorY + Line * (StoryLineH + StoryGap), Font, Fit);
		}
		CursorY += StoryH + 20.0f * S;
		const float Pulse = 0.72f + 0.28f * (0.5f + 0.5f * FMath::Sin(static_cast<float>(RealTime) * 3.4f));
		const float PromptW = PromptSize.X + 2.0f * PromptPadX;
		const float PromptX = ContentX + (ContentW - PromptW) * 0.5f;
		HUD.DrawRect(FLinearColor(0.11f, 0.075f, 0.025f, 0.92f), PromptX, CursorY, PromptW, PromptH);
		DrawCampFrame(HUD, PromptX, CursorY, PromptW, PromptH, FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.65f + 0.35f * Pulse), 2.0f * S);
		HUD.DrawText(Prompt, FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.80f + 0.20f * Pulse), PromptX + (PromptW - PromptSize.X) * 0.5f, CursorY + PromptPadY, Font, PromptScale);
	}

	struct FCampaignHudMemory
	{
		TWeakObjectPtr<const UWorld> World;
		bool bInitialized = false;
		ERTSCampaignPhase LastPhase = ERTSCampaignPhase::Briefing;
		bool bLastContested = false;
		bool bLastFriendlyInZone = false;
		bool bLastEvacReady = false;
		bool bLowTimeWarned = false;
		FString ToastText;
		double ToastStartReal = -1000.0;
		double ToastDuration = 4.2;
	};
	FCampaignHudMemory GCampaignHudMemory;

	void CampShowToast(const FString& Text, double NowReal, double Duration = 4.2)
	{
		GCampaignHudMemory.ToastText = Text;
		GCampaignHudMemory.ToastStartReal = NowReal;
		GCampaignHudMemory.ToastDuration = Duration;
	}

	void UpdateCampaignFeedback(const APlayerController& Player, const FRTSCombatSnapshot& Snapshot)
	{
		UWorld* World = Player.GetWorld();
		if (!World)
		{
			return;
		}
		const double NowReal = World->GetRealTimeSeconds();
		FCampaignHudMemory& Mem = GCampaignHudMemory;
		if (!Mem.bInitialized || Mem.World.Get() != World)
		{
			Mem = FCampaignHudMemory();
			Mem.World = World;
			Mem.bInitialized = true;
			Mem.LastPhase = Snapshot.CampaignPhase;
			Mem.bLastContested = Snapshot.bCaptureContested;
			Mem.bLastFriendlyInZone = Snapshot.bFriendlyInCaptureZone;
			Mem.bLastEvacReady = Snapshot.bCampaignEvacReady;
			if (Snapshot.CampaignPhase == ERTSCampaignPhase::Capture && Snapshot.bCampaignConfirmed)
			{
				CampShowToast(TEXT("链路计划已确认 · 率队进入 A 区接管中继站"), NowReal, 5.0);
			}
			return;
		}
		const ERTSCampaignPhase Phase = Snapshot.CampaignPhase;
		if (Phase != Mem.LastPhase)
		{
			const ERTSCampaignPhase Previous = Mem.LastPhase;
			Mem.LastPhase = Phase;
			Mem.bLastContested = Snapshot.bCaptureContested;
			Mem.bLastFriendlyInZone = Snapshot.bFriendlyInCaptureZone;
			Mem.bLastEvacReady = Snapshot.bCampaignEvacReady;
			if (Phase == ERTSCampaignPhase::Capture && Previous == ERTSCampaignPhase::Briefing)
			{
				CampShowToast(TEXT("链路计划已确认 · 率队进入 A 区接管中继站"), NowReal, 5.0);
			}
			else if (Phase == ERTSCampaignPhase::Capture && Previous == ERTSCampaignPhase::Defend)
			{
				CampShowToast(TEXT("中继站失守 · 重新占领 A 区并上传坐标"), NowReal, 4.5);
			}
			else if (Phase == ERTSCampaignPhase::Defend)
			{
				CampShowToast(TEXT("中继站已接管 · 独守 A 区累计上传坐标"), NowReal, 4.5);
			}
			else if (Phase == ERTSCampaignPhase::Evacuate)
			{
				CampShowToast(TEXT("坐标上传完成 · 立即前往南侧 E 撤离点！"), NowReal, 5.0);
			}
			return;
		}
		if (Phase == ERTSCampaignPhase::Defend)
		{
			const bool bPausedContest = Snapshot.bCaptureContested;
			const bool bPausedLeft = !Snapshot.bFriendlyInCaptureZone;
			if (bPausedContest && !Mem.bLastContested)
			{
				CampShowToast(TEXT("敌方进入 A 区 · 上传暂停"), NowReal, 3.2);
			}
			else if (!bPausedContest && Mem.bLastContested && !bPausedLeft)
			{
				CampShowToast(TEXT("A 区已肃清 · 上传继续"), NowReal, 3.0);
			}
			else if (bPausedLeft && !bPausedContest && Mem.bLastFriendlyInZone)
			{
				CampShowToast(TEXT("小队离开 A 区 · 上传暂停"), NowReal, 3.2);
			}
			else if (!bPausedLeft && !Mem.bLastFriendlyInZone && !bPausedContest)
			{
				CampShowToast(TEXT("小队回到 A 区 · 上传继续"), NowReal, 3.0);
			}
			Mem.bLastContested = bPausedContest;
			Mem.bLastFriendlyInZone = Snapshot.bFriendlyInCaptureZone;
		}
		else if (Phase == ERTSCampaignPhase::Evacuate)
		{
			if (Snapshot.bCampaignEvacReady && !Mem.bLastEvacReady)
			{
				CampShowToast(TEXT("全员进入 E 区 · 保持连续 2 秒完成撤离"), NowReal, 3.4);
			}
			else if (!Snapshot.bCampaignEvacReady && Mem.bLastEvacReady)
			{
				CampShowToast(TEXT("撤离中断 · 需重新在 E 区连续保持 2 秒"), NowReal, 3.4);
			}
			Mem.bLastEvacReady = Snapshot.bCampaignEvacReady;
		}
		if (!Mem.bLowTimeWarned && Snapshot.CampaignMatchRemainingSeconds > 0.0f && Snapshot.CampaignMatchRemainingSeconds <= 15.0f)
		{
			Mem.bLowTimeWarned = true;
			CampShowToast(TEXT("风暴窗口仅剩 15 秒！"), NowReal, 4.0);
		}
	}

	void DrawCampaignToast(AHUD& HUD, UFont* Font, int32 Width, int32 Height, float S, float BarBottom, double RealTime)
	{
		const FCampaignHudMemory& Mem = GCampaignHudMemory;
		if (Mem.ToastText.IsEmpty())
		{
			return;
		}
		const double Age = RealTime - Mem.ToastStartReal;
		if (Age < 0.0 || Age >= Mem.ToastDuration)
		{
			return;
		}
		float Alpha = 1.0f;
		if (Age < 0.25) { Alpha = static_cast<float>(Age / 0.25); }
		if (Age > Mem.ToastDuration - 0.6) { Alpha = FMath::Clamp(static_cast<float>((Mem.ToastDuration - Age) / 0.6), 0.0f, 1.0f); }
		const float MaxW = FMath::Min(Width * 0.44f, 560.0f * S);
		const float Scale = CampFitScale(HUD, Font, Mem.ToastText, 0.68f * S, MaxW);
		const FVector2D TextSize = CampMeasure(HUD, Font, Mem.ToastText, Scale);
		const float PadX = 15.0f * S;
		const float PadY = 8.0f * S;
		const float Lead = 8.0f * S;
		const float W = TextSize.X + Lead + 2.0f * PadX;
		const float H = TextSize.Y + 2.0f * PadY;
		const float X = (Width - W) * 0.5f;
		const float Y = FMath::Clamp(BarBottom + 10.0f * S, 0.0f, Height - H - 8.0f);
		HUD.DrawRect(FLinearColor(CampNavy.R, CampNavy.G, CampNavy.B, 0.86f * Alpha), X, Y, W, H);
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.95f * Alpha), X, Y, 3.5f * S, H);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.45f * Alpha), X, Y, W, 1.5f * S);
		HUD.DrawText(Mem.ToastText, FLinearColor(0.96f, 0.98f, 1.0f, Alpha), X + PadX + Lead, Y + PadY, Font, Scale);
	}

	float DrawCampaignObjectiveBar(AHUD& HUD, UFont* Font, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height, float S, double RealTime)
	{
		const ERTSCampaignPhase Phase = Snapshot.CampaignPhase;
		const FLinearColor Accent = CampPhaseAccent(Phase);
		const float BarW = FMath::Min(Width * 0.46f, 760.0f * S);
		const float PadX = 14.0f * S;
		const float PadY = 9.0f * S;
		const float InnerW = FMath::Max(120.0f, BarW - 2.0f * PadX);
		const float ChipScale = 0.64f * S;
		const float TitleScaleBase = 0.88f * S;
		const float TimerScale = 0.78f * S;
		const float SmallScale = 0.62f * S;

		int32 StageIndex = 1;
		if (Phase == ERTSCampaignPhase::Defend) { StageIndex = 2; }
		else if (Phase == ERTSCampaignPhase::Evacuate) { StageIndex = 3; }
		const FString PhaseChip = FString::Printf(TEXT("阶段 %d/3"), StageIndex);
		const FString PhaseTitle = CampPhaseTitle(Phase);
		const FString TimerText = FString::Printf(TEXT("剩余 %s"), *FormatMatchClock(Snapshot.CampaignMatchRemainingSeconds));
		const FVector2D ChipSize = CampMeasure(HUD, Font, PhaseChip, ChipScale);
		const FVector2D TimerSize = CampMeasure(HUD, Font, TimerText, TimerScale);
		const float TitleAvail = FMath::Max(60.0f * S, InnerW - ChipSize.X - TimerSize.X - 22.0f * S);
		const float TitleScale = CampFitScale(HUD, Font, PhaseTitle, TitleScaleBase, TitleAvail);
		const FVector2D TitleSize = CampMeasure(HUD, Font, PhaseTitle, TitleScale);
		const float HeaderH = FMath::Max(ChipSize.Y, FMath::Max(TitleSize.Y, TimerSize.Y));

		float Fraction = 0.0f;
		FLinearColor FillA(0.10f, 0.50f, 1.0f), FillB(0.40f, 0.95f, 1.0f);
		FString LeftText;
		FString StatusText;
		FLinearColor StatusColor = Accent;
		float FillAlpha = 1.0f;
		if (Phase == ERTSCampaignPhase::Capture)
		{
			const float Goal = FMath::Max(0.1f, CaptureFullSeconds());
			const float Progress = Snapshot.CaptureProgressSeconds;
			Fraction = FMath::Clamp(FMath::Abs(Progress) / Goal, 0.0f, 1.0f);
			if (Progress >= 0.0f)
			{
				LeftText = FString::Printf(TEXT("接管进度 %.1f / %.1f 秒"), FMath::Min(Progress, Goal), Goal);
				FillA = FLinearColor(0.10f, 0.50f, 1.0f);
				FillB = FLinearColor(0.40f, 0.95f, 1.0f);
			}
			else
			{
				LeftText = FString::Printf(TEXT("红方推进 %.1f / %.1f 秒"), FMath::Min(-Progress, Goal), Goal);
				FillA = FLinearColor(1.0f, 0.28f, 0.20f);
				FillB = FLinearColor(1.0f, 0.62f, 0.24f);
			}
			if (Snapshot.bCaptureContested)
			{
				StatusText = TEXT("争夺中 · 接管暂停");
				StatusColor = CampWarn;
			}
			else if (Snapshot.bFriendlyInCaptureZone)
			{
				if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy)
				{
					StatusText = TEXT("解除红方控制中");
					StatusColor = CampCyan;
				}
				else
				{
					StatusText = TEXT("接管中 · 保持驻留");
					StatusColor = CampCyan;
				}
			}
			else if (Snapshot.bEnemyInCaptureZone)
			{
				StatusText = TEXT("红方正在推进");
				StatusColor = CampWarn;
			}
			else if (Snapshot.CaptureOwner == ERTSCaptureOwner::Enemy)
			{
				StatusText = TEXT("红方控制中 · 进入 A 区解除");
				StatusColor = CampWarn;
			}
			else
			{
				StatusText = TEXT("进入 A 区开始接管");
				StatusColor = CampMuted;
			}
		}
		else if (Phase == ERTSCampaignPhase::Defend)
		{
			const float Goal = FMath::Max(0.1f, Snapshot.CampaignDefendGoalSeconds);
			const float Value = FMath::Clamp(Snapshot.CampaignDefendSeconds, 0.0f, Goal);
			Fraction = FMath::Clamp(Value / Goal, 0.0f, 1.0f);
			FillA = FLinearColor(1.0f, 0.56f, 0.20f);
			FillB = FLinearColor(1.0f, 0.86f, 0.44f);
			LeftText = FString::Printf(TEXT("上传进度 %.1f / %.1f 秒"), Value, Goal);
			if (Snapshot.bCaptureContested)
			{
				StatusText = TEXT("争夺中 · 上传暂停");
				StatusColor = CampWarn;
				FillAlpha = 0.55f;
			}
			else if (!Snapshot.bFriendlyInCaptureZone)
			{
				StatusText = TEXT("已离圈 · 上传暂停");
				StatusColor = CampWarn;
				FillAlpha = 0.55f;
			}
			else
			{
				StatusText = TEXT("独守上传中");
				StatusColor = CampGold;
			}
		}
		else
		{
			const float Goal = FMath::Max(0.1f, Snapshot.CampaignEvacGoalSeconds);
			const float Value = FMath::Clamp(Snapshot.CampaignEvacSeconds, 0.0f, Goal);
			Fraction = FMath::Clamp(Value / Goal, 0.0f, 1.0f);
			FillA = FLinearColor(0.10f, 0.72f, 0.52f);
			FillB = FLinearColor(0.40f, 1.0f, 0.80f);
			LeftText = FString::Printf(TEXT("撤离保持 %.1f / %.1f 秒  ·  到位 %d/%d"), Value, Goal, Snapshot.CampaignEvacPresent, Snapshot.CampaignEvacRequired);
			if (Snapshot.bCampaignEvacReady)
			{
				StatusText = TEXT("正在撤离 · 保持不断");
				StatusColor = CampMint;
			}
			else if (Snapshot.CampaignEvacPresent > 0)
			{
				StatusText = Snapshot.CampaignEvacRequired > 0 && Snapshot.CampaignEvacRequired < 3
					? FString(TEXT("人数不足 · 需全员到位"))
					: FString::Printf(TEXT("人数不足 · 需 %d 人"), Snapshot.CampaignEvacRequired);
				StatusColor = CampWarn;
			}
			else
			{
				StatusText = TEXT("前往南侧 E 撤离点");
				StatusColor = CampCyan;
			}
		}

		const float StatusScale = CampFitScale(HUD, Font, LeftText + StatusText, SmallScale, FMath::Max(80.0f, InnerW - 18.0f * S));
		const FVector2D LeftSize = CampMeasure(HUD, Font, LeftText, StatusScale);
		const FVector2D StatusSize = CampMeasure(HUD, Font, StatusText, StatusScale);
		const float Row3H = FMath::Max(LeftSize.Y, StatusSize.Y);
		const float BarH = 8.0f * S;
		const float GapAbove = 8.0f * S, GapBelow = 8.0f * S;
		const float TotalH = PadY * 2.0f + HeaderH + GapAbove + BarH + GapBelow + Row3H;
		const float BarX = (Width - BarW) * 0.5f;
		const float BarY = 86.0f * S;

		HUD.DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.35f), BarX + 2.0f * S, BarY + 3.0f * S, BarW, TotalH);
		HUD.DrawRect(FLinearColor(CampNavy.R, CampNavy.G, CampNavy.B, 0.92f), BarX, BarY, BarW, TotalH);
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.90f), BarX, BarY, BarW, 2.5f * S);
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.92f), BarX, BarY, 3.5f * S, TotalH);
		HUD.DrawRect(FLinearColor(1.0f, 1.0f, 1.0f, 0.12f), BarX, BarY + TotalH - 1.5f * S, BarW, 1.5f * S);

		const float X = BarX + PadX;
		float Y = BarY + PadY;
		HUD.DrawText(PhaseChip, Accent, X, Y + (HeaderH - ChipSize.Y) * 0.5f, Font, ChipScale);
		const float TitleX = X + ChipSize.X + 10.0f * S;
		HUD.DrawText(PhaseTitle, CampText, TitleX, Y + (HeaderH - TitleSize.Y) * 0.5f, Font, TitleScale);
		FLinearColor TimerColor = CampText;
		if (Snapshot.CampaignMatchRemainingSeconds <= 15.0f)
		{
			const float Pulse = 0.64f + 0.36f * (0.5f + 0.5f * FMath::Sin(static_cast<float>(RealTime) * 7.0f));
			TimerColor = FLinearColor(1.0f, 0.74f, 0.30f, Pulse);
		}
		HUD.DrawText(TimerText, TimerColor, BarX + BarW - PadX - TimerSize.X, Y + (HeaderH - TimerSize.Y) * 0.5f, Font, TimerScale);
		Y += HeaderH + GapAbove;
		DrawCampBar(HUD, X, Y, InnerW, BarH, Fraction, FillA, FillB, FillAlpha);
		Y += BarH + GapBelow;
		HUD.DrawText(LeftText, FLinearColor(0.84f, 0.92f, 0.98f, 0.96f), X, Y + (Row3H - LeftSize.Y) * 0.5f, Font, StatusScale);
		HUD.DrawText(StatusText, StatusColor, X + InnerW - StatusSize.X, Y + (Row3H - StatusSize.Y) * 0.5f, Font, StatusScale);
		return BarY + TotalH;
	}

	void DrawCampaignEvacZone(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, int32 Width, int32 Height, float Scale, double RealTime)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		const FVector Center = Snapshot.CampaignEvacCenter;
		const double Radius = FMath::Max(1.0, static_cast<double>(Snapshot.CampaignEvacRadius));
		const FVector Base(Center.X, Center.Y, Center.Z + 6.0);
		const FLinearColor MintLine(0.22f, 1.0f, 0.72f, 0.96f);
		const FLinearColor DarkLine(0.004f, 0.016f, 0.04f, 0.86f);
		const float Pulse = 0.5f + 0.5f * FMath::Sin(static_cast<float>(RealTime) * 3.6f);

		constexpr int32 Segments = 48;
		TArray<FVector2D> Ring;
		Ring.SetNum(Segments);
		bool bRingProjected = true;
		for (int32 Index = 0; Index < Segments && bRingProjected; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			const FVector World = Base + FVector(FMath::Cos(Angle) * Radius, FMath::Sin(Angle) * Radius, 0.0);
			bRingProjected = Player.ProjectWorldLocationToScreen(World, Ring[Index]);
		}
		bool bRingVisible = false;
		if (bRingProjected)
		{
			float MinX = Ring[0].X, MaxX = Ring[0].X, MinY = Ring[0].Y, MaxY = Ring[0].Y;
			for (int32 Index = 1; Index < Segments; ++Index)
			{
				MinX = FMath::Min(MinX, Ring[Index].X);
				MaxX = FMath::Max(MaxX, Ring[Index].X);
				MinY = FMath::Min(MinY, Ring[Index].Y);
				MaxY = FMath::Max(MaxY, Ring[Index].Y);
			}
			bRingVisible = MaxX >= 0.0f && MinX <= Width && MaxY >= 0.0f && MinY <= Height;
		}
		if (bRingVisible)
		{
			for (int32 Index = 0; Index < Segments; ++Index)
			{
				const FVector2D& A = Ring[Index];
				const FVector2D& B = Ring[(Index + 1) % Segments];
				HUD.DrawLine(A.X, A.Y, B.X, B.Y, DarkLine, 9.0f * Scale);
			}
			for (int32 Index = 0; Index < Segments; ++Index)
			{
				const FVector2D& A = Ring[Index];
				const FVector2D& B = Ring[(Index + 1) % Segments];
				HUD.DrawLine(A.X, A.Y, B.X, B.Y, FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.62f + 0.30f * Pulse), 4.0f * Scale);
			}
			constexpr int32 InnerSegments = 32;
			TArray<FVector2D> Inner;
			Inner.SetNum(InnerSegments);
			bool bInnerOk = true;
			for (int32 Index = 0; Index < InnerSegments && bInnerOk; ++Index)
			{
				const double Angle = 2.0 * PI * Index / InnerSegments;
				const FVector World = Base + FVector(FMath::Cos(Angle) * Radius * 0.62, FMath::Sin(Angle) * Radius * 0.62, 0.0);
				bInnerOk = Player.ProjectWorldLocationToScreen(World, Inner[Index]);
			}
			if (bInnerOk)
			{
				for (int32 Index = 0; Index < InnerSegments; Index += 2)
				{
					const FVector2D& A = Inner[Index];
					const FVector2D& B = Inner[(Index + 1) % InnerSegments];
					HUD.DrawLine(A.X, A.Y, B.X, B.Y, FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.58f), 2.2f * Scale);
				}
			}
			const float Cycle = FMath::Fmod(static_cast<float>(RealTime) * 0.42f, 1.0f);
			const double PulseRadius = Radius * (0.22 + 0.78 * Cycle);
			TArray<FVector2D> PulseRing;
			PulseRing.SetNum(InnerSegments);
			bool bPulseOk = true;
			for (int32 Index = 0; Index < InnerSegments && bPulseOk; ++Index)
			{
				const double Angle = 2.0 * PI * Index / InnerSegments;
				const FVector World = Base + FVector(FMath::Cos(Angle) * PulseRadius, FMath::Sin(Angle) * PulseRadius, 0.0);
				bPulseOk = Player.ProjectWorldLocationToScreen(World, PulseRing[Index]);
			}
			if (bPulseOk)
			{
				const float PulseAlpha = FMath::Clamp((1.0f - Cycle) * 0.55f, 0.0f, 0.55f);
				for (int32 Index = 0; Index < InnerSegments; ++Index)
				{
					const FVector2D& A = PulseRing[Index];
					const FVector2D& B = PulseRing[(Index + 1) % InnerSegments];
					HUD.DrawLine(A.X, A.Y, B.X, B.Y, FLinearColor(MintLine.R, MintLine.G, MintLine.B, PulseAlpha), 2.0f * Scale);
				}
			}
		}

		FVector2D CenterScreen = FVector2D::ZeroVector;
		const bool bCenterProjected = Player.ProjectWorldLocationToScreen(Base, CenterScreen);
		const float SafeLeft = 26.0f * Scale, SafeRight = Width - 26.0f * Scale;
		const float SafeTop = 196.0f * Scale, SafeBottom = Height - 26.0f * Scale;
		const bool bCenterOnScreen = bCenterProjected && CenterScreen.X >= SafeLeft && CenterScreen.X <= SafeRight
			&& CenterScreen.Y >= SafeTop && CenterScreen.Y <= SafeBottom;

		if (bCenterOnScreen)
		{
			FVector2D BeaconTop;
			if (Player.ProjectWorldLocationToScreen(Base + FVector(0.0, 0.0, 320.0), BeaconTop))
			{
				HUD.DrawLine(CenterScreen.X, CenterScreen.Y, BeaconTop.X, BeaconTop.Y, DarkLine, 6.0f * Scale);
				HUD.DrawLine(CenterScreen.X, CenterScreen.Y, BeaconTop.X, BeaconTop.Y, FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.90f), 2.4f * Scale);
			}
			const float BadgeR = 16.0f * Scale;
			DrawCampFilledCircle(HUD, CenterScreen, BadgeR, FLinearColor(0.006f, 0.020f, 0.048f, 0.95f), 16);
			DrawCombatRing(HUD, CenterScreen, BadgeR + 3.0f * Scale, FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.35f), 4.5f * Scale, 24);
			DrawCombatRing(HUD, CenterScreen, BadgeR, MintLine, 2.6f * Scale, 24);
			const float LetterScale = 0.92f * Scale;
			const FVector2D LetterSize = CampMeasure(HUD, Font, TEXT("E"), LetterScale);
			HUD.DrawText(TEXT("E"), FLinearColor(0.98f, 1.0f, 1.0f, 1.0f), CenterScreen.X - LetterSize.X * 0.5f, CenterScreen.Y - LetterSize.Y * 0.5f, Font, LetterScale);

			const FString Label = FString::Printf(TEXT("撤离点 E · 到位 %d/%d"), Snapshot.CampaignEvacPresent, Snapshot.CampaignEvacRequired);
			const float LabelScale = 0.62f * Scale;
			const FVector2D LabelSize = CampMeasure(HUD, Font, Label, LabelScale);
			const float LabelPadX = 8.0f * Scale, LabelPadY = 4.0f * Scale;
			const float ChipW = LabelSize.X + LabelPadX * 2.0f + 4.0f * Scale;
			const float ChipH = LabelSize.Y + LabelPadY * 2.0f;
			const float ChipX = FMath::Clamp(CenterScreen.X - ChipW * 0.5f, 6.0f, Width - ChipW - 6.0f);
			const float ChipY = FMath::Clamp(CenterScreen.Y - BadgeR - 12.0f * Scale - ChipH, SafeTop - 6.0f * Scale, Height - ChipH - 6.0f);
			HUD.DrawRect(FLinearColor(CampNavy.R, CampNavy.G, CampNavy.B, 0.86f), ChipX, ChipY, ChipW, ChipH);
			HUD.DrawRect(MintLine, ChipX, ChipY, 3.5f * Scale, ChipH);
			HUD.DrawText(Label, FLinearColor(0.94f, 1.0f, 0.97f, 0.98f), ChipX + LabelPadX + 4.0f * Scale, ChipY + LabelPadY, Font, LabelScale);
			return;
		}

		FVector CamLoc = Center + FVector(0.0, 0.0, 400.0);
		FRotator CamRot = FRotator::ZeroRotator;
		if (const APlayerController& PC = Player; PC.PlayerCameraManager)
		{
			CamLoc = PC.PlayerCameraManager->GetCameraLocation();
			CamRot = PC.PlayerCameraManager->GetCameraRotation();
		}
		const FRotationMatrix RotMat(CamRot);
		const FVector CamRight = RotMat.GetScaledAxis(EAxis::Y);
		const FVector CamUp = RotMat.GetScaledAxis(EAxis::Z);
		const FVector ToTarget = Base - CamLoc;
		FVector2D Dir(FVector::DotProduct(ToTarget, CamRight), -FVector::DotProduct(ToTarget, CamUp));
		if (Dir.SizeSquared() < 1.0e-4)
		{
			Dir = FVector2D(0.0, 1.0);
		}
		Dir.Normalize();
		const FVector2D ScreenCenter(Width * 0.5f, Height * 0.52f);
		const float EdgeLeft = 86.0f * Scale, EdgeRight = Width - 86.0f * Scale;
		const float EdgeTop = 206.0f * Scale, EdgeBottom = Height - 96.0f * Scale;
		float T = 100000.0f;
		if (FMath::Abs(Dir.X) > 1.0e-4)
		{
			const float TX = ((Dir.X > 0.0f ? EdgeRight : EdgeLeft) - ScreenCenter.X) / Dir.X;
			if (TX > 0.0f) { T = FMath::Min(T, TX); }
		}
		if (FMath::Abs(Dir.Y) > 1.0e-4)
		{
			const float TY = ((Dir.Y > 0.0f ? EdgeBottom : EdgeTop) - ScreenCenter.Y) / Dir.Y;
			if (TY > 0.0f) { T = FMath::Min(T, TY); }
		}
		if (T > 99999.0f) { T = 100.0f; }
		const FVector2D P = ScreenCenter + Dir * T;
		const FVector2D Perp(-Dir.Y, Dir.X);
		const float MarkerR = 26.0f * Scale;
		const float MarkerPulse = 0.65f + 0.35f * Pulse;
		DrawCampFilledCircle(HUD, P, MarkerR, FLinearColor(0.006f, 0.020f, 0.048f, 0.90f), 16);
		DrawCombatRing(HUD, P, MarkerR + 3.0f * Scale, FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.35f * MarkerPulse), 4.0f * Scale, 22);
		DrawCombatRing(HUD, P, MarkerR, FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.95f), 2.6f * Scale, 22);
		const FVector2D Tip = P + Dir * (MarkerR + 20.0f * Scale);
		const FVector2D WingL = P + Dir * (MarkerR - 4.0f * Scale) + Perp * 14.0f * Scale;
		const FVector2D WingR = P + Dir * (MarkerR - 4.0f * Scale) - Perp * 14.0f * Scale;
		HUD.DrawLine(WingL.X, WingL.Y, Tip.X, Tip.Y, DarkLine, 7.0f * Scale);
		HUD.DrawLine(WingR.X, WingR.Y, Tip.X, Tip.Y, DarkLine, 7.0f * Scale);
		HUD.DrawLine(WingL.X, WingL.Y, Tip.X, Tip.Y, MintLine, 3.0f * Scale);
		HUD.DrawLine(WingR.X, WingR.Y, Tip.X, Tip.Y, MintLine, 3.0f * Scale);
		const float LetterScale = 0.88f * Scale;
		const FVector2D LetterSize = CampMeasure(HUD, Font, TEXT("E"), LetterScale);
		HUD.DrawText(TEXT("E"), FLinearColor(0.98f, 1.0f, 1.0f, 1.0f), P.X - LetterSize.X * 0.5f, P.Y - LetterSize.Y * 0.5f, Font, LetterScale);

		const float DistMeters = static_cast<float>(FVector::Dist2D(CamLoc, Base) / 100.0);
		const FString Label = FString::Printf(TEXT("南侧撤离点 E · %.0fm · 到位 %d/%d"), DistMeters, Snapshot.CampaignEvacPresent, Snapshot.CampaignEvacRequired);
		const float LabelScale = CampFitScale(HUD, Font, Label, 0.64f * Scale, Width * 0.42f);
		const FVector2D LabelSize = CampMeasure(HUD, Font, Label, LabelScale);
		const float LabelPadX = 10.0f * Scale, LabelPadY = 5.0f * Scale;
		const float ChipW = LabelSize.X + 2.0f * LabelPadX;
		const float ChipH = LabelSize.Y + 2.0f * LabelPadY;
		const FVector2D Inward = P - Dir * (MarkerR + 48.0f * Scale);
		const float ChipX = FMath::Clamp(Inward.X - ChipW * 0.5f, 8.0f, Width - ChipW - 8.0f);
		const float ChipY = FMath::Clamp(Inward.Y - ChipH * 0.5f, 136.0f * Scale, Height - ChipH - 8.0f);
		HUD.DrawRect(FLinearColor(CampNavy.R, CampNavy.G, CampNavy.B, 0.88f), ChipX, ChipY, ChipW, ChipH);
		HUD.DrawRect(MintLine, ChipX, ChipY, 3.5f * Scale, ChipH);
		HUD.DrawRect(FLinearColor(MintLine.R, MintLine.G, MintLine.B, 0.5f), ChipX, ChipY, ChipW, 1.5f * Scale);
		HUD.DrawText(Label, FLinearColor(0.94f, 1.0f, 0.97f, 0.98f), ChipX + LabelPadX, ChipY + LabelPadY, Font, LabelScale);
	}

	void DrawCampaignOutpost(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const FRTSGarrisonSnapshot& Garrison, const TArray<FName>& SelectedGroups, int32 Width, int32 Height, float S, float BarBottom, const FBox2D& StatusPanelRect)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		if (!Font || !Garrison.bEnabled || Width <= 0 || Height <= 0)
		{
			return;
		}
		const FVector Center = Garrison.Center;
		FVector2D CenterScreen = FVector2D::ZeroVector;
		if (!Player.ProjectWorldLocationToScreen(Center + FVector(0.0, 0.0, 140.0), CenterScreen))
		{
			return;
		}
		if (CenterScreen.X < -Width * 0.25f || CenterScreen.X > Width * 1.25f || CenterScreen.Y < -Height * 0.25f || CenterScreen.Y > Height * 1.25f)
		{
			return;
		}
		float TopScreenY = CenterScreen.Y;
		const auto IncludeTop = [&](const FVector& WorldPoint)
		{
			FVector2D Screen;
			if (Player.ProjectWorldLocationToScreen(WorldPoint, Screen))
			{
				TopScreenY = FMath::Min(TopScreenY, Screen.Y);
			}
		};
		for (const FVector& Slot : Garrison.SlotLocations)
		{
			IncludeTop(Slot + FVector(0.0, 0.0, 415.0));
		}
		for (int32 SX = -1; SX <= 1; SX += 2)
		{
			for (int32 SY = -1; SY <= 1; SY += 2)
			{
				IncludeTop(Center + FVector(SX * Garrison.HalfWidth, SY * Garrison.HalfHeight, 122.0));
			}
		}
		IncludeTop(Center + FVector(Garrison.HalfWidth - 65.0, Garrison.HalfHeight - 105.0, 512.0));

		const FLinearColor OwnerColor = Garrison.Owner == ERTSCaptureOwner::Friendly ? CampMint
			: (Garrison.Owner == ERTSCaptureOwner::Enemy ? FLinearColor(1.0f, 0.38f, 0.28f, 1.0f) : CampGold);
		const FString OwnerText = Garrison.Owner == ERTSCaptureOwner::Friendly ? TEXT("蓝方")
			: (Garrison.Owner == ERTSCaptureOwner::Enemy ? TEXT("红方") : TEXT("中立"));
		const FString Header = FString::Printf(TEXT("B 前哨站  ·  归属 %s"), *OwnerText);
		FString StatusSuffix;
		if (Garrison.bContested) { StatusSuffix = TEXT("  ·  争夺中"); }
		else if (Garrison.bEntering) { StatusSuffix = TEXT("  ·  进驻中"); }
		else if (Garrison.bGarrisoned) { StatusSuffix = TEXT("  ·  驻守中"); }
		else if (Garrison.bFrozen) { StatusSuffix = TEXT("  ·  冻结"); }
		const float Goal = FMath::Max(0.1f, Garrison.CaptureGoalSeconds);
		const float Progress = FMath::Clamp(Garrison.CaptureProgressSeconds, 0.0f, Goal);
		const FString Status = FString::Printf(TEXT("到位 %d/%d  ·  进度 %.1f/%.1f 秒%s"),
			Garrison.ArrivedCount, FMath::Max(1, Garrison.Capacity), Progress, Goal, *StatusSuffix);

		TSet<FName> UniqueGroups;
		TArray<FName> FriendlyGroups;
		for (FName Group : SelectedGroups)
		{
			if (Group.IsNone() || UniqueGroups.Contains(Group))
			{
				continue;
			}
			UniqueGroups.Add(Group);
			for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
			{
				if (Squad.GroupKey == Group && Squad.Faction == ERTSCombatFaction::Friendly)
				{
					FriendlyGroups.Add(Group);
					break;
				}
			}
		}
		FString Hint;
		FLinearColor HintColor = CampText;
		if (UniqueGroups.Num() == 0)
		{
			Hint = TEXT("操作：选中一支友队后按 B 进驻");
			HintColor = CampMuted;
		}
		else if (UniqueGroups.Num() > 1)
		{
			Hint = FString::Printf(TEXT("操作：已选 %d 队 · 请只选一支友队再按 B"), UniqueGroups.Num());
			HintColor = CampWarn;
		}
		else if (FriendlyGroups.Num() != 1)
		{
			Hint = TEXT("操作：未选中有效友队 · 左键选择后可进驻");
			HintColor = CampWarn;
		}
		else
		{
			const FName Group = FriendlyGroups[0];
			const FRTSCombatSquadSnapshot* Squad = nullptr;
			for (const FRTSCombatSquadSnapshot& Entry : Snapshot.Squads)
			{
				if (Entry.GroupKey == Group)
				{
					Squad = &Entry;
					break;
				}
			}
			if (!Squad || Squad->AliveCount <= 0)
			{
				Hint = TEXT("操作：所选小队已无存活成员");
				HintColor = CampWarn;
			}
			else if (IsP8VehicleGroupKey(Group))
			{
				Hint = TEXT("操作：装甲车辆不可进驻前哨站");
				HintColor = CampMuted;
			}
			else if (Squad->bRetreating)
			{
				Hint = TEXT("操作：队伍撤退中 · 暂不可进驻");
				HintColor = CampWarn;
			}
			else if (Garrison.bFrozen)
			{
				Hint = TEXT("操作：已暂停/冻结 · 暂不可执行");
				HintColor = CampWarn;
			}
			else if (!Garrison.ReservedGroup.IsNone() && Garrison.ReservedGroup == Group)
			{
				Hint = Garrison.bGarrisoned ? TEXT("操作：按 B 撤出前哨站") : TEXT("操作：按 B 取消进驻并撤出");
				HintColor = CampMint;
			}
			else if (Garrison.bReservedByEnemy)
			{
				Hint = TEXT("操作：敌方占用 · 暂不可进驻");
				HintColor = CampWarn;
			}
			else if (!Garrison.ReservedGroup.IsNone())
			{
				Hint = TEXT("操作：前哨站已有其他友队 · 暂不可进驻");
				HintColor = CampMuted;
			}
			else
			{
				Hint = TEXT("操作：按 B 进驻前哨站");
				HintColor = CampGold;
			}
		}

		const float MaxPanelW = FMath::Min(Width * 0.44f, 600.0f * S);
		const float PadX = 11.0f * S;
		const float PadY = 7.0f * S;
		const float Lead = 5.0f * S;
		const float InnerMaxW = FMath::Max(120.0f, MaxPanelW - 2.0f * PadX - Lead);
		const float HeaderScale = CampFitScale(HUD, Font, Header, 0.66f * S, InnerMaxW);
		const float StatusScale = CampFitScale(HUD, Font, Status, 0.60f * S, InnerMaxW);
		const float HintScale = CampFitScale(HUD, Font, Hint, 0.60f * S, InnerMaxW);
		const FVector2D HeaderSize = CampMeasure(HUD, Font, Header, HeaderScale);
		const FVector2D StatusSize = CampMeasure(HUD, Font, Status, StatusScale);
		const FVector2D HintSize = CampMeasure(HUD, Font, Hint, HintScale);
		const float BarH = 4.0f * S;
		const float RowGap = 3.5f * S;
		const float InnerW = FMath::Max(HeaderSize.X, FMath::Max(StatusSize.X, HintSize.X));
		const float PanelW = InnerW + Lead + 2.0f * PadX;
		const float PanelH = 2.0f * PadY + HeaderSize.Y + RowGap + StatusSize.Y + RowGap + BarH + RowGap + HintSize.Y;

		float X = CenterScreen.X - PanelW * 0.5f;
		float Y = TopScreenY - 10.0f * S - PanelH;
		const float Margin = 8.0f * S;
		const float MinY = BarBottom + 8.0f * S;
		X = FMath::Clamp(X, Margin, FMath::Max(Margin, Width - PanelW - Margin));
		Y = FMath::Clamp(Y, MinY, FMath::Max(MinY, Height - PanelH - Margin));
		const float Gap = 8.0f * S;
		const auto Overlap = [](const FBox2D& A, const FBox2D& B)
		{
			return A.bIsValid && B.bIsValid && A.Intersect(B);
		};
		FBox2D Chip(FVector2D(X, Y), FVector2D(X + PanelW, Y + PanelH));
		if (Overlap(Chip, StatusPanelRect))
		{
			X = StatusPanelRect.Min.X - Gap - PanelW;
			Chip = FBox2D(FVector2D(X, Y), FVector2D(X + PanelW, Y + PanelH));
		}
		if (GMapLayout.bValid && GMapLayout.Frame == GFrameCounter)
		{
			if (Overlap(Chip, GMapLayout.Panel))
			{
				X = GMapLayout.Panel.Min.X - Gap - PanelW;
				Chip = FBox2D(FVector2D(X, Y), FVector2D(X + PanelW, Y + PanelH));
			}
		}
		if (GQueueFrame == GFrameCounter && Overlap(Chip, GQueuePanelRect))
		{
			X = GQueuePanelRect.Min.X - Gap - PanelW;
			Chip = FBox2D(FVector2D(X, Y), FVector2D(X + PanelW, Y + PanelH));
		}
		if (Overlap(Chip, GCommandPanelRect))
		{
			X = GCommandPanelRect.Max.X + Gap;
		}
		if (Overlap(Chip, GSupplyPanelRect))
		{
			Y = GSupplyPanelRect.Max.Y + Gap;
			Chip = FBox2D(FVector2D(X, Y), FVector2D(X + PanelW, Y + PanelH));
		}
		X = FMath::Clamp(X, Margin, FMath::Max(Margin, Width - PanelW - Margin));
		Y = FMath::Clamp(Y, MinY, FMath::Max(MinY, Height - PanelH - Margin));

		HUD.DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.32f), X + 2.0f * S, Y + 3.0f * S, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(CampNavy.R, CampNavy.G, CampNavy.B, 0.90f), X, Y, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(OwnerColor.R, OwnerColor.G, OwnerColor.B, 0.95f), X, Y, 3.5f * S, PanelH);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.60f), X, Y, PanelW, 1.5f * S);
		HUD.DrawRect(FLinearColor(OwnerColor.R, OwnerColor.G, OwnerColor.B, 0.16f), X, Y, PanelW, HeaderSize.Y + 2.0f * RowGap);
		const float TextX = X + PadX + Lead;
		float CursorY = Y + PadY;
		HUD.DrawText(Header, FLinearColor(0.98f, 1.0f, 0.99f, 0.98f), TextX, CursorY, Font, HeaderScale);
		CursorY += HeaderSize.Y + RowGap;
		HUD.DrawText(Status, Garrison.bContested ? FLinearColor(1.0f, 0.86f, 0.44f, 0.98f) : CampText, TextX, CursorY, Font, StatusScale);
		CursorY += StatusSize.Y + RowGap;
		FLinearColor FillA(0.22f, 0.86f, 1.0f);
		FLinearColor FillB(0.24f, 1.0f, 0.76f);
		if (Garrison.CapturingSide == ERTSCaptureOwner::Enemy || (Garrison.CapturingSide == ERTSCaptureOwner::None && Garrison.Owner == ERTSCaptureOwner::Enemy))
		{
			FillA = FLinearColor(1.0f, 0.28f, 0.20f);
			FillB = FLinearColor(1.0f, 0.62f, 0.24f);
		}
		if (Garrison.bContested)
		{
			FillA = CampWarn;
			FillB = CampGold;
		}
		DrawCampBar(HUD, TextX, CursorY, InnerW, BarH, Progress / Goal, FillA, FillB, 1.0f);
		CursorY += BarH + RowGap;
		HUD.DrawText(Hint, HintColor, TextX, CursorY, Font, HintScale);
	}

	void DrawSupplyAssemblyGround(AHUD& HUD, const APlayerController& Player, UFont* Font, const FRTSSupplySnapshot& Supply, const FRTSGarrisonSnapshot& Garrison, int32 Width, int32 Height, float S)
	{
		const double Radius = static_cast<double>(Supply.AssemblyRadius);
		if (Width <= 0 || Height <= 0 || Radius <= 1.0)
		{
			return;
		}
		const FVector Center(Supply.ExitLocation.X, Supply.ExitLocation.Y, Supply.ExitLocation.Z + 6.0);
		const int32 Segments = 56;
		TArray<FVector2D> Points;
		TArray<FVector> RingWorld;
		TArray<bool> bOnScreen;
		Points.SetNum(Segments);
		RingWorld.SetNum(Segments);
		bOnScreen.SetNum(Segments);
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			RingWorld[Index] = Center + FVector(FMath::Cos(Angle) * Radius, FMath::Sin(Angle) * Radius, 0.0);
			bOnScreen[Index] = Player.ProjectWorldLocationToScreen(RingWorld[Index], Points[Index]);
		}
		const auto InsideBuilding = [&Garrison](const FVector& World)
		{
			return Garrison.bEnabled && Garrison.HalfWidth > 0.0f && Garrison.HalfHeight > 0.0f
				&& FMath::Abs(World.X - Garrison.Center.X) <= Garrison.HalfWidth + 1.0f
				&& FMath::Abs(World.Y - Garrison.Center.Y) <= Garrison.HalfHeight + 1.0f;
		};
		const FLinearColor LineColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.58f);
		const FLinearColor DarkLine(Ink.R, Ink.G, Ink.B, 0.36f);
		const float LineW = 1.5f * S;
		const float DarkW = 3.2f * S;
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			if ((Index % 4) >= 2)
			{
				continue;
			}
			const int32 Next = (Index + 1) % Segments;
			if (!bOnScreen[Index] || !bOnScreen[Next])
			{
				continue;
			}
			if (InsideBuilding(RingWorld[Index]) || InsideBuilding(RingWorld[Next]))
			{
				continue;
			}
			const FVector2D& A = Points[Index];
			const FVector2D& B = Points[Next];
			if ((A.X < -40.0f && B.X < -40.0f) || (A.X > Width + 40.0f && B.X > Width + 40.0f)
				|| (A.Y < -40.0f && B.Y < -40.0f) || (A.Y > Height + 40.0f && B.Y > Height + 40.0f))
			{
				continue;
			}
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, DarkLine, DarkW);
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, LineColor, LineW);
		}
		FVector2D ExitScreen;
		if (!Player.ProjectWorldLocationToScreen(Supply.ExitLocation + FVector(0.0, 0.0, 12.0), ExitScreen))
		{
			return;
		}
		if (ExitScreen.X < -20.0f || ExitScreen.X > Width + 20.0f || ExitScreen.Y < -20.0f || ExitScreen.Y > Height + 20.0f)
		{
			return;
		}
		const float MarkerR = 8.0f * S;
		const float MarkerThick = 1.7f * S;
		DrawCombatRing(HUD, ExitScreen, MarkerR + 2.2f * S, FLinearColor(Ink.R, Ink.G, Ink.B, 0.66f), 4.0f * S, 16);
		DrawCombatRing(HUD, ExitScreen, MarkerR, FLinearColor(CampMint.R, CampMint.G, CampMint.B, 0.92f), MarkerThick, 16);
		HUD.DrawRect(CampMint, ExitScreen.X - 1.6f * S, ExitScreen.Y - 1.6f * S, 3.2f * S, 3.2f * S);
		if (Font)
		{
			const FString Label = TEXT("补员集合");
			const float LabelScale = 0.50f * S;
			const FVector2D LabelSize = CampMeasure(HUD, Font, Label, LabelScale);
			const float PadX = 4.0f * S;
			const float PadY = 2.0f * S;
			const float LabelW = LabelSize.X + 2.0f * PadX;
			const float LabelH = LabelSize.Y + 2.0f * PadY;
			const float LabelX = FMath::Clamp(ExitScreen.X - LabelW * 0.5f, 4.0f, FMath::Max(4.0f, Width - LabelW - 4.0f));
			float LabelY = ExitScreen.Y - MarkerR - 8.0f * S - LabelH;
			if (LabelY < 4.0f)
			{
				LabelY = ExitScreen.Y + MarkerR + 8.0f * S;
			}
			LabelY = FMath::Clamp(LabelY, 4.0f, FMath::Max(4.0f, Height - LabelH - 4.0f));
			HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.62f), LabelX, LabelY, LabelW, LabelH);
			HUD.DrawRect(CampMint, LabelX, LabelY, 1.6f * S, LabelH);
			HUD.DrawText(Label, FLinearColor(0.94f, 1.0f, 0.98f, 0.96f), LabelX + PadX, LabelY + PadY, Font, LabelScale);
		}
	}

	void DrawSupplyPanel(AHUD& HUD, UFont* Font, const FRTSSupplySnapshot& Supply, const TArray<FName>& SelectedGroups, const APlayerController& Player, const URTSCombatSimulation* CombatSim, const FRTSGarrisonSnapshot& Garrison, int32 Width, int32 Height, float S)
	{
		GSupplyPanelRect = FBox2D(ForceInit);
		if (!Font || !Supply.bEnabled || Width <= 0 || Height <= 0)
		{
			return;
		}
		struct FSupplyLine
		{
			FString Text;
			FLinearColor Color;
		};
		TArray<FSupplyLine> Lines;
		const FLinearColor TextColor(0.92f, 0.97f, 1.0f, 0.98f);
		const FLinearColor BrightCyan = FMath::Lerp(CampCyan, FLinearColor::White, 0.18f);
		const FLinearColor BrightGold = FMath::Lerp(CampGold, FLinearColor::White, 0.12f);

		const FRTSSupplyGroupSnapshot* SelectedSupplyGroup = nullptr;
		if (SelectedGroups.Num() == 1)
		{
			for (const FRTSSupplyGroupSnapshot& Group : Supply.Groups)
			{
				if (Group.GroupKey == SelectedGroups[0])
				{
					SelectedSupplyGroup = &Group;
					break;
				}
			}
		}
		if (SelectedSupplyGroup && Supply.bFriendlyHoldsB && SelectedSupplyGroup->AliveCount < SelectedSupplyGroup->RosterCap)
		{
			DrawSupplyAssemblyGround(HUD, Player, Font, Supply, Garrison, Width, Height, S);
		}

		const ERTSSupplyProductionStopReason StopReason = CombatSim
			? CombatSim->GetSupplyProductionStopReason(Supply)
			: ERTSSupplyProductionStopReason::Disabled;
		FString IncomeText;
		FLinearColor IncomeColor = CampMuted;
		switch (StopReason)
		{
		case ERTSSupplyProductionStopReason::None:
			if (Supply.bIncomeActive)
			{
				IncomeText = FString::Printf(TEXT("+%d/秒"), Supply.IncomePerSecond);
				IncomeColor = CampMint;
			}
			else
			{
				IncomeText = TEXT("等待收益");
				IncomeColor = CampMuted;
			}
			break;
		case ERTSSupplyProductionStopReason::AtCap:
			IncomeText = TEXT("已满");
			IncomeColor = CampGold;
			break;
		case ERTSSupplyProductionStopReason::Frozen:
			IncomeText = TEXT("暂停");
			IncomeColor = CampMuted;
			break;
		case ERTSSupplyProductionStopReason::NotHoldingB:
			IncomeText = TEXT("先占B");
			IncomeColor = CampWarn;
			break;
		case ERTSSupplyProductionStopReason::Contested:
			IncomeText = TEXT("争夺中");
			IncomeColor = CampWarn;
			break;
		case ERTSSupplyProductionStopReason::Disabled:
		default:
			IncomeText = TEXT("停产");
			IncomeColor = CampMuted;
			break;
		}

		const FString HeaderText = FString::Printf(TEXT("补给  %d/%d"), Supply.Balance, Supply.MaxBalance);

		// N replacement line: live selected roster, fee, and prediction-driven short status.
		const FName SelectedKey = SelectedGroups.Num() == 1 ? SelectedGroups[0] : NAME_None;
		FRTSSupplyRequestStatus ReplaceStatus;
		const ERTSSupplyRequestResult ReplaceResult = CombatSim
			? CombatSim->EvaluateSupplyReplacementFromSnapshot(Supply, SelectedKey, &ReplaceStatus)
			: ERTSSupplyRequestResult::Disabled;
		const int32 ReplaceCost = ReplaceStatus.Cost > 0 ? ReplaceStatus.Cost : Supply.ReplacementCost;
		const int32 ReplaceShortfall = FMath::Max(0, ReplaceCost - Supply.Balance);
		FString ReplaceState;
		FLinearColor ReplaceStateColor = CampMuted;
		if (SelectedGroups.Num() != 1)
		{
			ReplaceState = SelectedGroups.Num() > 1
				? FString::Printf(TEXT("已选%d队·需单选"), SelectedGroups.Num())
				: FString(TEXT("需单选"));
		}
		else
		{
			switch (ReplaceResult)
			{
			case ERTSSupplyRequestResult::Ok:
				ReplaceState = TEXT("可用");
				ReplaceStateColor = BrightCyan;
				break;
			case ERTSSupplyRequestResult::NotHoldingB:
				ReplaceState = TEXT("先占B");
				ReplaceStateColor = CampWarn;
				break;
			case ERTSSupplyRequestResult::Contested:
				ReplaceState = TEXT("B争夺中");
				ReplaceStateColor = CampWarn;
				break;
			case ERTSSupplyRequestResult::InsufficientFunds:
				ReplaceState = FString::Printf(TEXT("缺%d"), ReplaceShortfall);
				ReplaceStateColor = CampWarn;
				break;
			case ERTSSupplyRequestResult::RosterFull:
				ReplaceState = TEXT("满编");
				ReplaceStateColor = CampGold;
				break;
			case ERTSSupplyRequestResult::GroupBusy:
				if (ReplaceStatus.bGarrisoned || ReplaceStatus.BusyReason == ERTSSupplyGroupBusyReason::Garrisoned)
				{
					ReplaceState = TEXT("驻扎·按B撤出");
					ReplaceStateColor = CampGold;
				}
				else if (ReplaceStatus.bRetreating || ReplaceStatus.BusyReason == ERTSSupplyGroupBusyReason::Retreating)
				{
					ReplaceState = TEXT("撤退中");
					ReplaceStateColor = CampWarn;
				}
				else
				{
					ReplaceState = TEXT("等待到达");
					ReplaceStateColor = CampGold;
				}
				break;
			case ERTSSupplyRequestResult::NotInAssemblyArea:
				ReplaceState = TEXT("等待到达");
				ReplaceStateColor = CampGold;
				break;
			case ERTSSupplyRequestResult::NoMembers:
				ReplaceState = TEXT("无存活");
				ReplaceStateColor = CampWarn;
				break;
			case ERTSSupplyRequestResult::NotFriendlyGroup:
				ReplaceState = TEXT("仅友军");
				ReplaceStateColor = CampWarn;
				break;
			case ERTSSupplyRequestResult::Paused:
				ReplaceState = TEXT("已暂停");
				ReplaceStateColor = CampMuted;
				break;
			case ERTSSupplyRequestResult::Briefing:
			case ERTSSupplyRequestResult::Buffer:
				ReplaceState = TEXT("未开放");
				ReplaceStateColor = CampMuted;
				break;
			case ERTSSupplyRequestResult::Terminal:
				ReplaceState = TEXT("已结束");
				ReplaceStateColor = CampMuted;
				break;
			case ERTSSupplyRequestResult::InvalidGroup:
			case ERTSSupplyRequestResult::Disabled:
			default:
				ReplaceState = TEXT("不可用");
				ReplaceStateColor = CampMuted;
				break;
			}
		}
		if (IsP8VehicleGroupKey(SelectedKey))
		{
			ReplaceState = TEXT("车辆不补员");
			ReplaceStateColor = CampMuted;
		}
		FString ReplaceText = FString::Printf(TEXT("N 补员 %d人 -%d"), Supply.ReplacementUnits, ReplaceCost);
		if (SelectedSupplyGroup)
		{
			FString ShortName = SelectedSupplyGroup->GroupKey.ToString();
			ShortName.RemoveFromStart(TEXT("P02_Combat_"));
			ReplaceText += FString::Printf(TEXT(" · %s %d/%d"), *ShortName, SelectedSupplyGroup->AliveCount, SelectedSupplyGroup->RosterCap);
		}
		ReplaceText += FString::Printf(TEXT(" · %s"), *ReplaceState);

		// V reinforcement line: fee, shortfall/used state and live G4 headcount.
		const FRTSSupplyGroupSnapshot* G4Group = nullptr;
		for (const FRTSSupplyGroupSnapshot& Group : Supply.Groups)
		{
			if (!Supply.ReinforcementGroupKey.IsNone() && Group.GroupKey == Supply.ReinforcementGroupKey)
			{
				G4Group = &Group;
				break;
			}
		}
		const int32 G4Alive = G4Group ? G4Group->AliveCount : 0;
		const int32 G4Cap = G4Group ? G4Group->RosterCap : Supply.ReinforcementUnits;
		FRTSSupplyRequestStatus ReinforceStatus;
		const ERTSSupplyRequestResult ReinforceResult = CombatSim
			? CombatSim->EvaluateSupplyReinforcementFromSnapshot(Supply, &ReinforceStatus)
			: ERTSSupplyRequestResult::Disabled;
		const int32 ReinforceCost = ReinforceStatus.Cost > 0 ? ReinforceStatus.Cost : Supply.ReinforcementCost;
		const int32 ReinforceShortfall = FMath::Max(0, ReinforceCost - Supply.Balance);
		FString ReinforceState;
		FLinearColor ReinforceStateColor = CampMuted;
		switch (ReinforceResult)
		{
		case ERTSSupplyRequestResult::Ok:
			ReinforceState = TEXT("可用");
			ReinforceStateColor = BrightGold;
			break;
		case ERTSSupplyRequestResult::ReinforcementUsed:
			ReinforceState = TEXT("已用");
			ReinforceStateColor = CampMuted;
			break;
		case ERTSSupplyRequestResult::NotHoldingB:
			ReinforceState = TEXT("先占B");
			ReinforceStateColor = CampWarn;
			break;
		case ERTSSupplyRequestResult::Contested:
			ReinforceState = TEXT("B争夺中");
			ReinforceStateColor = CampWarn;
			break;
		case ERTSSupplyRequestResult::InsufficientFunds:
			ReinforceState = FString::Printf(TEXT("缺%d"), ReinforceShortfall);
			ReinforceStateColor = CampWarn;
			break;
		case ERTSSupplyRequestResult::RosterFull:
			ReinforceState = TEXT("满编");
			ReinforceStateColor = CampGold;
			break;
		case ERTSSupplyRequestResult::Paused:
			ReinforceState = TEXT("已暂停");
			ReinforceStateColor = CampMuted;
			break;
		case ERTSSupplyRequestResult::Briefing:
		case ERTSSupplyRequestResult::Buffer:
			ReinforceState = TEXT("未开放");
			ReinforceStateColor = CampMuted;
			break;
		case ERTSSupplyRequestResult::Terminal:
			ReinforceState = TEXT("已结束");
			ReinforceStateColor = CampMuted;
			break;
		default:
			ReinforceState = TEXT("不可用");
			ReinforceStateColor = CampMuted;
			break;
		}
		const FString ReinforceText = FString::Printf(TEXT("V 增援 %d人 -%d · %s · G4 %d/%d"),
			Supply.ReinforcementUnits, ReinforceCost, *ReinforceState, G4Alive, G4Cap);

		Lines.Add({ReplaceText, ReplaceStateColor});
		Lines.Add({ReinforceText, ReinforceStateColor});

		const float PadX = 11.0f * S;
		const float PadY = 8.0f * S;
		const float RowGap = 3.0f * S;
		const float Lead = 5.0f * S;
		const float MaxInnerW = FMath::Max(150.0f * S, FMath::Min(Width * 0.46f, 640.0f * S) - 2.0f * PadX - Lead);
		float HeaderScale = 0.76f * S;
		float LineScale = 0.58f * S;
		float MaxLineW = 0.0f;
		for (const FSupplyLine& Line : Lines)
		{
			MaxLineW = FMath::Max(MaxLineW, CampMeasure(HUD, Font, Line.Text, LineScale).X);
		}
		if (MaxLineW > MaxInnerW)
		{
			LineScale *= MaxInnerW / MaxLineW;
		}
		FVector2D HeaderSize = CampMeasure(HUD, Font, HeaderText, HeaderScale);
		const FVector2D IncomeSize = CampMeasure(HUD, Font, IncomeText, LineScale);
		const float HeaderBudget = FMath::Max(80.0f * S, MaxInnerW - IncomeSize.X - 18.0f * S);
		if (HeaderSize.X > HeaderBudget)
		{
			HeaderScale *= HeaderBudget / HeaderSize.X;
			HeaderSize = CampMeasure(HUD, Font, HeaderText, HeaderScale);
		}
		float InnerW = FMath::Max(HeaderSize.X + IncomeSize.X + 18.0f * S, 210.0f * S);
		float LineH = 0.0f;
		for (const FSupplyLine& Line : Lines)
		{
			const FVector2D Size = CampMeasure(HUD, Font, Line.Text, LineScale);
			InnerW = FMath::Max(InnerW, Size.X);
			LineH = FMath::Max(LineH, Size.Y);
		}
		const float BarH = 4.0f * S;
		const float PanelW = InnerW + Lead + 2.0f * PadX;
		const float PanelH = 2.0f * PadY + HeaderSize.Y + RowGap + BarH + RowGap + LineH * Lines.Num() + RowGap * (Lines.Num() - 1);
		const float CountScale = FMath::Clamp(Height / 740.0f, 0.95f, 1.8f);
		const float Margin = 8.0f * S;
		const float MinX = 18.0f * CountScale;
		const float DefaultY = 78.0f * CountScale;
		float X = MinX;
		float Y = GCommandPanelRect.bIsValid ? GCommandPanelRect.Max.Y + 8.0f * S : DefaultY;
		X = FMath::Clamp(X, Margin, FMath::Max(Margin, Width - PanelW - Margin));
		const float MaxY = FMath::Max(Margin, Height - PanelH - 108.0f * S);
		Y = FMath::Clamp(Y, Margin, MaxY);

		GSupplyPanelRect = FBox2D(FVector2D(X, Y), FVector2D(X + PanelW, Y + PanelH));
		HUD.DrawRect(FLinearColor(0.0f, 0.0f, 0.0f, 0.30f), X + 2.0f * S, Y + 3.0f * S, PanelW, PanelH);
		HUD.DrawRect(CampNavy, X, Y, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.95f), X, Y, 3.5f * S, PanelH);
		HUD.DrawRect(FLinearColor(CampGold.R, CampGold.G, CampGold.B, 0.70f), X, Y, PanelW, 1.5f * S);
		HUD.DrawRect(FLinearColor(CampCyan.R, CampCyan.G, CampCyan.B, 0.10f), X, Y, PanelW, HeaderSize.Y + 2.0f * RowGap);

		const float TextX = X + PadX + Lead;
		float CursorY = Y + PadY;
		HUD.DrawText(HeaderText, TextColor, TextX, CursorY, Font, HeaderScale);
		HUD.DrawText(IncomeText, IncomeColor, X + PanelW - PadX - IncomeSize.X, CursorY + (HeaderSize.Y - IncomeSize.Y) * 0.5f, Font, LineScale);
		CursorY += HeaderSize.Y + RowGap;
		const float FillPct = Supply.MaxBalance > 0 ? static_cast<float>(Supply.Balance) / static_cast<float>(Supply.MaxBalance) : 0.0f;
		DrawCampBar(HUD, TextX, CursorY, InnerW, BarH, FillPct, FLinearColor(0.06f, 0.46f, 1.0f), CampGold, 1.0f);
		CursorY += BarH + RowGap;
		for (const FSupplyLine& Line : Lines)
		{
			HUD.DrawText(Line.Text, Line.Color, TextX, CursorY, Font, LineScale);
			CursorY += LineH + RowGap;
		}
	}

	void DrawCampaignHUD(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const TArray<FRTSCombatEvent>& Events, const TArray<FName>& SelectedGroups, const FRTSCombatTuning& Tuning, int32 Width, int32 Height)
	{
		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		UWorld* World = Player.GetWorld();
		const double RealTime = World ? World->GetRealTimeSeconds() : 0.0;
		const float S = FMath::Clamp(Height / 900.0f, 0.80f, 1.35f);

		if (Snapshot.bCampaignBriefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Briefing)
		{
			GCampaignHudMemory = FCampaignHudMemory();
			DrawCampaignBriefing(HUD, Font, Snapshot, Width, Height, RealTime);
			return;
		}
		if (Snapshot.CampaignPhase == ERTSCampaignPhase::Resolved || Snapshot.Outcome != ERTSCombatOutcome::Ongoing)
		{
			DrawCampaignSettlement(HUD, Font, Snapshot, Width, Height, RealTime);
			return;
		}

		if (Snapshot.bCaptureEnabled)
		{
			DrawCaptureZone(HUD, Player, Snapshot, Width, Height, S);
		}
		if (Snapshot.CampaignPhase == ERTSCampaignPhase::Evacuate)
		{
			DrawCampaignEvacZone(HUD, Player, Snapshot, Width, Height, S, RealTime);
		}

		const FHudFogInfo& Fog = GetHudFogInfo(&Player);
		const float BarWidth = 44.0f * S;
		const float HealthHeight = 5.0f * S;
		const float EnergyHeight = 3.0f * S;
		const float BarGap = 2.0f * S;
		for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
		{
			if (!Unit.bAlive) { continue; }
			if (!IsHudUnitVisible(Fog, Unit)) { continue; }
			FVector2D Screen;
			if (!Player.ProjectWorldLocationToScreen(Unit.Location + FVector(0.0, 0.0, 408.0), Screen)) { continue; }
			if (Screen.X < 0.0f || Screen.Y < 0.0f || Screen.X > Width || Screen.Y > Height) { continue; }
			const FLinearColor UnitColor = CombatGroupColor(Unit.GroupKey, Unit.Faction);
			const float UnitBarX = Screen.X - BarWidth * 0.5f;
			const float UnitBarY = Screen.Y;
			HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.84f), UnitBarX - 2.0f, UnitBarY - 2.0f, BarWidth + 4.0f, HealthHeight + EnergyHeight + BarGap + 4.0f);
			const float HealthPct = Unit.MaxHealth > 0.0f ? FMath::Clamp(Unit.Health / Unit.MaxHealth, 0.0f, 1.0f) : 0.0f;
			HUD.DrawRect(FLinearColor(UnitColor.R, UnitColor.G, UnitColor.B, 0.98f), UnitBarX, UnitBarY, BarWidth * HealthPct, HealthHeight);
			const float EnergyPct = Unit.MaxEnergy > 0.0f ? FMath::Clamp(Unit.Energy / Unit.MaxEnergy, 0.0f, 1.0f) : 0.0f;
			const FLinearColor EnergyColor = Unit.bRecharging ? FLinearColor(1.0f, 0.72f, 0.20f, 0.98f) : FLinearColor(0.78f, 0.94f, 1.0f, 0.90f);
			HUD.DrawRect(EnergyColor, UnitBarX, UnitBarY + HealthHeight + BarGap, BarWidth * EnergyPct, EnergyHeight);
		}

		DrawEnemyGroupTags(HUD, Player, Snapshot, Fog, Width, Height, S, 190.0f * S);
		DrawCombatCoverPoints(HUD, Player, Snapshot, SelectedGroups, Width, Height, S);

		int32 G1Alive = 0, G1Total = 0, G2Alive = 0, G2Total = 0, G3Alive = 0, G3Total = 0, G4Alive = 0, G4Total = 0;
		int32 G5Alive = 0, G5Total = 0, G6Alive = 0, G6Total = 0, G7Alive = 0, G7Total = 0, G8Alive = 0, G8Total = 0, G9Alive = 0, G9Total = 0;
		for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
		{
			const FString Key = Unit.GroupKey.ToString();
			if (Key.EndsWith(TEXT("G1"))) { ++G1Total; if (Unit.bAlive) { ++G1Alive; } }
			else if (Key.EndsWith(TEXT("G2"))) { ++G2Total; if (Unit.bAlive) { ++G2Alive; } }
			else if (Key.EndsWith(TEXT("G3"))) { ++G3Total; if (Unit.bAlive) { ++G3Alive; } }
			else if (Key.EndsWith(TEXT("G4"))) { ++G4Total; if (Unit.bAlive) { ++G4Alive; } }
			else if (Key.EndsWith(TEXT("G5"))) { ++G5Total; if (Unit.bAlive) { ++G5Alive; } }
			else if (Key.EndsWith(TEXT("G6"))) { ++G6Total; if (Unit.bAlive) { ++G6Alive; } }
			else if (Key.EndsWith(TEXT("G7"))) { ++G7Total; if (Unit.bAlive) { ++G7Alive; } }
			else if (Key.EndsWith(TEXT("G8"))) { ++G8Total; if (Unit.bAlive) { ++G8Alive; } }
			else if (Key.EndsWith(TEXT("G9"))) { ++G9Total; if (Unit.bAlive) { ++G9Alive; } }
			else if (Unit.Faction == ERTSCombatFaction::Enemy) { ++G2Total; if (Unit.bAlive) { ++G2Alive; } }
		}
		struct FCampPanelLine
		{
			FString Text;
			FLinearColor Color;
			FLinearColor Swatch;
			bool bHasSwatch = false;
		};
		TArray<FCampPanelLine> Lines;
		const FLinearColor Accent = CampPhaseAccent(Snapshot.CampaignPhase);
		FString Header = FString::Printf(TEXT("中继站行动  ·  %s"), *CampPhaseTitle(Snapshot.CampaignPhase));
		if (Snapshot.bPaused) { Header += TEXT("  ·  已暂停"); }
		Lines.Add({Header, Accent, Accent, false});
		if (Fog.bActive)
		{
			const int32 VisibleG2 = FogGroupCount(Fog.VisibleByGroup, TEXT("G2"));
			const int32 LostG2 = FogGroupCount(Fog.LostByGroup, TEXT("G2"));
			const int32 VisibleG7 = FogGroupCount(Fog.VisibleByGroup, TEXT("G7"));
			const int32 LostG7 = FogGroupCount(Fog.LostByGroup, TEXT("G7"));
			const int32 VisibleG8 = FogGroupCount(Fog.VisibleByGroup, TEXT("G8"));
			const int32 LostG8 = FogGroupCount(Fog.LostByGroup, TEXT("G8"));
			const int32 VisibleG9 = FogGroupCount(Fog.VisibleByGroup, TEXT("G9"));
			const int32 LostG9 = FogGroupCount(Fog.LostByGroup, TEXT("G9"));
			Lines.Add({FString::Printf(TEXT("友方 %d/%d    敌方 可见 %d · 失联 %d"), Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Fog.VisibleEnemyCount, Fog.LostEnemyCount), FLinearColor(0.94f, 0.97f, 1.0f, 0.98f), FLinearColor::White, false});
			Lines.Add({FString::Printf(TEXT("G1 蓝队  %d/%d"), G1Alive, G1Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true});
			Lines.Add({FString::Printf(TEXT("G3 青队  %d/%d"), G3Alive, G3Total), FLinearColor(0.54f, 0.94f, 1.0f, 0.98f), CombatCyan, true});
			if (G4Total > 0) { Lines.Add({FString::Printf(TEXT("G4 增援  %d/%d"), G4Alive, G4Total), FLinearColor(1.0f, 0.86f, 0.52f, 0.98f), CampGold, true}); }
			if (G5Total > 0) { Lines.Add({FString::Printf(TEXT("G5 反甲  %d/%d"), G5Alive, G5Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true}); }
			if (G6Total > 0) { Lines.Add({FString::Printf(TEXT("G6 装甲车  %d/%d"), G6Alive, G6Total), FLinearColor(0.46f, 0.72f, 1.0f, 0.98f), FLinearColor(0.03f, 0.36f, 0.95f, 1.0f), true}); }
			Lines.Add({FString::Printf(TEXT("G2 红队  可见 %d · 失联 %d  ·  敌方"), VisibleG2, LostG2), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true});
			if (G7Total > 0 && VisibleG7 + LostG7 > 0) { Lines.Add({FString::Printf(TEXT("G7 装甲车  可见 %d · 失联 %d  ·  敌方"), VisibleG7, LostG7), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true}); }
			if (G8Total > 0 && VisibleG8 + LostG8 > 0) { Lines.Add({FString::Printf(TEXT("G8  可见 %d · 失联 %d  ·  敌方"), VisibleG8, LostG8), FLinearColor(1.0f, 0.66f, 0.44f, 0.98f), FLinearColor(1.0f, 0.46f, 0.18f, 1.0f), true}); }
			if (G9Total > 0 && VisibleG9 + LostG9 > 0) { Lines.Add({FString::Printf(TEXT("G9  可见 %d · 失联 %d  ·  敌方"), VisibleG9, LostG9), FLinearColor(1.0f, 0.82f, 0.42f, 0.98f), FLinearColor(1.0f, 0.66f, 0.16f, 1.0f), true}); }
		}
		else
		{
			Lines.Add({FString::Printf(TEXT("友方 %d/%d    敌方 %d/%d"), Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Snapshot.EnemyAlive, Snapshot.EnemyTotal), FLinearColor(0.94f, 0.97f, 1.0f, 0.98f), FLinearColor::White, false});
			Lines.Add({FString::Printf(TEXT("G1 蓝队  %d/%d"), G1Alive, G1Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true});
			Lines.Add({FString::Printf(TEXT("G3 青队  %d/%d"), G3Alive, G3Total), FLinearColor(0.54f, 0.94f, 1.0f, 0.98f), CombatCyan, true});
			if (G4Total > 0) { Lines.Add({FString::Printf(TEXT("G4 增援  %d/%d"), G4Alive, G4Total), FLinearColor(1.0f, 0.86f, 0.52f, 0.98f), CampGold, true}); }
			if (G5Total > 0) { Lines.Add({FString::Printf(TEXT("G5 反甲  %d/%d"), G5Alive, G5Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true}); }
			if (G6Total > 0) { Lines.Add({FString::Printf(TEXT("G6 装甲车  %d/%d"), G6Alive, G6Total), FLinearColor(0.46f, 0.72f, 1.0f, 0.98f), FLinearColor(0.03f, 0.36f, 0.95f, 1.0f), true}); }
			Lines.Add({FString::Printf(TEXT("G2 红队  %d/%d  ·  敌方"), G2Alive, G2Total), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true});
			if (G7Total > 0) { Lines.Add({FString::Printf(TEXT("G7 装甲车  %d/%d  ·  敌方"), G7Alive, G7Total), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true}); }
			if (G8Total > 0) { Lines.Add({FString::Printf(TEXT("G8  %d/%d  ·  敌方"), G8Alive, G8Total), FLinearColor(1.0f, 0.66f, 0.44f, 0.98f), FLinearColor(1.0f, 0.46f, 0.18f, 1.0f), true}); }
			if (G9Total > 0) { Lines.Add({FString::Printf(TEXT("G9  %d/%d  ·  敌方"), G9Alive, G9Total), FLinearColor(1.0f, 0.82f, 0.42f, 0.98f), FLinearColor(1.0f, 0.66f, 0.16f, 1.0f), true}); }
		}
		const float PanelTextScale = 0.80f * S;
		float MaxTextW = 0.0f, LineH = 0.0f;
		for (const FCampPanelLine& Line : Lines)
		{
			const FVector2D Size = CampMeasure(HUD, Font, Line.Text, PanelTextScale);
			MaxTextW = FMath::Max(MaxTextW, Size.X);
			LineH = FMath::Max(LineH, Size.Y);
		}
		const float PanelPadX = 13.0f * S, PanelPadY = 10.0f * S, PanelRowGap = 4.0f * S;
		const float SwatchW = 10.0f * S, SwatchH = 10.0f * S, SwatchGap = 7.0f * S;
		const float PanelW = MaxTextW + SwatchW + SwatchGap + 2.0f * PanelPadX;
		const float PanelH = 2.0f * PanelPadY + LineH * Lines.Num() + PanelRowGap * FMath::Max(0, Lines.Num() - 1);
		const float PanelX = Width - PanelW - 16.0f * S;
		const float PanelY = Height - PanelH - 16.0f * S;
		DrawTacticalMap(HUD, Font, GetHudFogInfo(&Player), Snapshot, Width, Height, PanelY);
		HUD.DrawRect(FLinearColor(CampNavy.R, CampNavy.G, CampNavy.B, 0.88f), PanelX, PanelY, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.95f), PanelX, PanelY, 4.0f * S, PanelH);
		HUD.DrawRect(FLinearColor(Accent.R, Accent.G, Accent.B, 0.85f), PanelX, PanelY, PanelW, 2.5f * S);
		float CursorY = PanelY + PanelPadY;
		for (const FCampPanelLine& Line : Lines)
		{
			float TextX = PanelX + PanelPadX;
			if (Line.bHasSwatch)
			{
				HUD.DrawRect(Line.Swatch, TextX, CursorY + (LineH - SwatchH) * 0.5f, SwatchW, SwatchH);
				TextX += SwatchW + SwatchGap;
			}
			HUD.DrawText(Line.Text, Line.Color, TextX, CursorY, Font, PanelTextScale);
			CursorY += LineH + PanelRowGap;
		}

		DrawCombatCommandPanel(HUD, Font, Snapshot, SelectedGroups, Tuning, S, Width, Height);

		const float BarBottom = DrawCampaignObjectiveBar(HUD, Font, Snapshot, Width, Height, S, RealTime);
		const URTSCombatSimulation* CombatSim = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (CombatSim && CombatSim->IsScenarioStarted())
		{
			const FRTSGarrisonSnapshot Garrison = CombatSim->GetGarrisonSnapshot();
			const FRTSSupplySnapshot Supply = CombatSim->GetSupplySnapshot();
			if (Supply.bEnabled)
			{
				DrawSupplyPanel(HUD, Font, Supply, SelectedGroups, Player, CombatSim, Garrison, Width, Height, S);
			}
			if (Garrison.bEnabled)
			{
				const FBox2D StatusPanelRect(FVector2D(PanelX, PanelY), FVector2D(PanelX + PanelW, PanelY + PanelH));
				DrawCampaignOutpost(HUD, Player, Snapshot, Garrison, SelectedGroups, Width, Height, S, BarBottom, StatusPanelRect);
			}
		}
		UpdateCampaignFeedback(Player, Snapshot);
		DrawCampaignToast(HUD, Font, Width, Height, S, BarBottom, RealTime);
	}

	void DrawTacticalMap(AHUD& HUD, UFont* Font, const FHudFogInfo& Fog, const FRTSCombatSnapshot& State,
		int32 Width, int32 Height, float Bottom)
	{
		GMapLayout = FTacticalMapLayout();
		if (!Fog.bActive || !Fog.Simulation || State.Outcome != ERTSCombatOutcome::Ongoing || State.bCampaignBriefing) { return; }
		const FRTSFogGridInfo& Grid = Fog.Simulation->GetFogGridInfo();
		FTacticalMapLayout Layout;
		if (!ComputeTacticalMapLayout(Grid, Width, Height, Bottom, GQueueBottom, GQueueFrame == GFrameCounter, Layout)) { return; }
		Layout.Owner = HUD.GetOwningPlayerController();
		Layout.Frame = GFrameCounter;
		GMapLayout = Layout;
		const float S = Layout.Scale;
		const float Margin = Layout.Margin, Header = Layout.Header, Pixel = Layout.Pixel;
		const float W = Layout.Body.Max.X - Layout.Body.Min.X, H = Layout.Body.Max.Y - Layout.Body.Min.Y;
		const float X = Layout.Body.Min.X, Y = Layout.Body.Min.Y;
		const FLinearColor Frame(.11f,.35f,.44f,.96f), White(.85f,.96f,1.f), Gold(1.f,.69f,.18f);
		HUD.DrawRect(FLinearColor(.008f,.023f,.044f,.98f),X-Margin,Y-Header,W+2*Margin,H+Margin+Header);
		HUD.DrawRect(CombatCyan,X-Margin,Y-Header,38*S,2*S);
		HUD.DrawRect(Frame,X-Margin+38*S,Y-Header,W+2*Margin-38*S,1*S);
		HUD.DrawText(TEXT("战术地图"),White,X,Y-Header+5*S,Font,.59f*S);
		const FString Intel = FString::Printf(TEXT("可见 %d   失联 %d"),Fog.VisibleEnemyCount,Fog.LostEnemyCount);
		float TW=0, TH=0;
		HUD.GetTextSize(Intel,TW,TH,Font,.51f*S);
		if (TW+69*S < W) { HUD.DrawText(Intel,Fog.LostEnemyCount ? Gold : Mint,X+W-TW,Y-Header+6*S,Font,.51f*S); }
		HUD.DrawRect(Frame,X-1,Y-1,W+2,H+2);
		HUD.DrawRect(FLinearColor(.005f,.013f,.025f),X,Y,W,H);
		const FLinearColor Shades[] = {Ink,FLinearColor(.038f,.081f,.122f),FLinearColor(.095f,.24f,.29f),FLinearColor(.56f,.70f,.75f)};
		for (const FMapStrip& Strip : GMapStrips)
		{
			HUD.DrawRect(Shades[Strip.Shade], X+W-Strip.EndX*Pixel, Y+H-(Strip.Y+1)*Pixel, (Strip.EndX-Strip.X)*Pixel, Pixel);
		}
		for (int32 K=1; K<4; ++K)
		{
			const FLinearColor Mesh(.30f,.67f,.76f,.10f);
			HUD.DrawLine(X+W*K/4,Y,X+W*K/4,Y+H,Mesh,1);
			HUD.DrawLine(X,Y+H*K/4,X+W,Y+H*K/4,Mesh,1);
		}
		// +Y up and -X right: fixed north, preserving the game's handedness.
		auto Map = [](const FVector& P) { return GMapLayout.Project(P); };
		// Project the camera's four ground corners; clip each segment against map bounds.
		FVector2D Corners[4];
		bool bFootprint = true;
		for (int32 K=0; K<4; ++K)
		{
			FVector O=FVector::ZeroVector, D=FVector::ZeroVector;
			HUD.Deproject(K==1 || K==2 ? Width : 0, K>=2 ? Height : 0, O, D);
			if (D.Z >= -1.e-5) { bFootprint=false; break; }
			Corners[K]=Map(O-D*(O.Z/D.Z));
		}
		for (int32 K=0; bFootprint && K<4; ++K)
		{
			const FVector2D A=Corners[K], D=Corners[(K+1)%4]-A;
			double Lo=0, Hi=1;
			auto Clip=[&](double Start,double Delta,double Min,double Max)
			{
				if (FMath::Abs(Delta)<1.e-7) { return Start>=Min && Start<=Max; }
				const double T=(Min-Start)/Delta, U=(Max-Start)/Delta;
				Lo=FMath::Max(Lo,FMath::Min(T,U)); Hi=FMath::Min(Hi,FMath::Max(T,U));
				return Lo<=Hi;
			};
			if (Clip(A.X,D.X,X,X+W) && Clip(A.Y,D.Y,Y,Y+H))
			{ HUD.DrawLine(A.X+D.X*Lo,A.Y+D.Y*Lo,A.X+D.X*Hi,A.Y+D.Y*Hi,FLinearColor(.72f,.91f,1,.7f),1.2f*S); }
		}
		if (State.bCampaignEnabled && Fog.Simulation && Fog.Simulation->IsGarrisonEnabled())
		{
			const FRTSGarrisonSnapshot Garrison = Fog.Simulation->GetGarrisonSnapshot();
			const FVector2D P=Map(Garrison.Center);
			const FLinearColor BAccent=Garrison.Owner==ERTSCaptureOwner::Friendly ? Mint : (Garrison.Owner==ERTSCaptureOwner::Enemy ? CombatRed : Gold);
			DrawCombatRing(HUD,P,7.5f*S,FLinearColor(Ink.R,Ink.G,Ink.B,.92f),3.2f*S,12);
			DrawCombatRing(HUD,P,7.5f*S,BAccent,1.5f*S,12);
			HUD.DrawRect(Ink,P.X+5.5f*S,P.Y-15.5f*S,12.5f*S,13.5f*S);
			HUD.DrawRect(FLinearColor(BAccent.R,BAccent.G,BAccent.B,.9f),P.X+5.5f*S,P.Y-15.5f*S,12.5f*S,1.5f*S);
			HUD.DrawText(TEXT("B"),BAccent,P.X+7.5f*S,P.Y-15.5f*S,Font,.52f*S);
		}
		for (const FRTSCombatUnitSnapshot& Unit : State.Units)
		{
			if (Unit.Faction != ERTSCombatFaction::Friendly || !Unit.bAlive) { continue; }
			const FVector2D P=Map(Unit.Location);
			HUD.DrawRect(CombatGroupColor(Unit.GroupKey,Unit.Faction),P.X-2*S,P.Y-2*S,4*S,4*S);
		}
		for (const FRTSFogMemoryEntry& M : Fog.Memory)
		{
			if (M.bCurrentlyVisible || Fog.VisibleEnemyKeys.Contains(M.UnitKey)) { continue; }
			FLinearColor Lost=Gold;
			Lost.A=FMath::Clamp(1.f-M.LastSeenAge/FMath::Max(.01f,Grid.MemorySeconds),0.f,1.f);
			DrawCombatRing(HUD,Map(M.LastSeenLocation),3.6f*S,Lost,1.5f*S,4);
		}
		for (const FRTSFogVisibleUnit& Enemy : Fog.VisibleEnemies)
		{
			const FVector2D P=Map(Enemy.Location);
			HUD.DrawRect(CombatRed,P.X-2.3*S,P.Y-2.3*S,4.6f*S,4.6f*S);
		}
		if (State.bCaptureEnabled)
		{
			const bool bExit=State.bCampaignEnabled && State.CampaignPhase==ERTSCampaignPhase::Evacuate;
			const FVector2D P=Map(bExit ? State.CampaignEvacCenter : State.CaptureCenter);
			const FLinearColor Accent=bExit ? Mint : Gold;
			DrawCombatRing(HUD,P,8*S,Accent,1.5f*S,16);
			HUD.DrawRect(Ink,P.X+7*S,P.Y-17*S,13*S,15*S);
			HUD.DrawText(bExit ? TEXT("E") : TEXT("A"),Accent,P.X+9*S,P.Y-17*S,Font,.60f*S);
		}
	}
}

RTSSelectionHUD::EMapHit RTSSelectionHUD::HitTacticalMap(const APlayerController& Player, const FVector2D& Cursor, FVector2D* OutWorld)
{
	const FTacticalMapLayout& Layout = GMapLayout;
	if (Layout.Owner.Get() != &Player || !Layout.bValid || GFrameCounter - Layout.Frame > 1)
	{
		return EMapHit::Outside;
	}
	int32 W = 0, H = 0;
	Player.GetViewportSize(W, H);
	return HitTacticalMapLayout(Layout, FIntPoint(W, H), Cursor, OutWorld);
}

void RTSSelectionHUD::DrawCombatHUD(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const TArray<FRTSCombatEvent>& Events, const TArray<FName>& SelectedGroups, const FRTSCombatTuning& Tuning, int32 Width, int32 Height)
{
	GMapLayout = FTacticalMapLayout(); // Hidden/undersized maps must not leave a live input rectangle.
	GCommandPanelRect = FBox2D(ForceInit);
	GSupplyPanelRect = FBox2D(ForceInit);
	EnsureFogLayerDrawn(HUD);
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Width <= 0 || Height <= 0)
	{
		return;
	}
	const FHudFogInfo& Fog = GetHudFogInfo(&Player);
	DrawFogLostContactMarkers(HUD, Player, Snapshot, Width, Height);
	if (Snapshot.bCampaignEnabled)
	{
		DrawCampaignHUD(HUD, Player, Snapshot, Events, SelectedGroups, Tuning, Width, Height);
		return;
	}
	const float Scale = FMath::Clamp(Height / 1050.0f, 0.72f, 1.35f);
	const float Now = Snapshot.ElapsedSeconds;

	// 1) Brief world-space pulses and hit hints. Freeze/fade them out while paused so old events do not linger.
	if (!Snapshot.bPaused)
	{
		for (const FRTSCombatEvent& Event : Events)
		{
			const float Age = static_cast<float>(Now - Event.TimeSeconds);
			if (Age < 0.0f)
			{
				continue;
			}
			if (!IsHudEventVisible(Fog, Snapshot, Event))
			{
				continue;
			}
			if (Event.Type == ERTSCombatEventType::FirePulse && Age <= 0.26f)
			{
				const FRTSCombatUnitSnapshot* Source = FindCombatUnit(Snapshot, Event.SourceKey);
				const FRTSCombatUnitSnapshot* Target = FindCombatUnit(Snapshot, Event.TargetKey);
				if (!Source || !Target)
				{
					continue;
				}
				FVector2D From, To;
				if (!Player.ProjectWorldLocationToScreen(Source->Location + FVector(0.0, 0.0, 220.0), From)
					|| !Player.ProjectWorldLocationToScreen(Target->Location + FVector(0.0, 0.0, 220.0), To))
				{
					continue;
				}
				const float Fade = FMath::Clamp(1.0f - Age / 0.26f, 0.0f, 1.0f);
				const FLinearColor Base = CombatGroupColor(Source->GroupKey, Source->Faction);
				HUD.DrawLine(From.X, From.Y, To.X, To.Y, FLinearColor(Ink.R, Ink.G, Ink.B, 0.55f * Fade), 6.0f * Scale);
				HUD.DrawLine(From.X, From.Y, To.X, To.Y, FLinearColor(Base.R, Base.G, Base.B, 0.95f * Fade), 2.5f * Scale);
				DrawCombatRing(HUD, To, 24.0f + 46.0f * (Age / 0.26f), FLinearColor(Base.R, Base.G, Base.B, 0.65f * Fade), 2.0f * Scale, 16);
			}
			else if (Event.Type == ERTSCombatEventType::DamageApplied && Age <= 0.46f)
			{
				const FRTSCombatUnitSnapshot* Target = FindCombatUnit(Snapshot, Event.TargetKey);
				if (!Target)
				{
					continue;
				}
				FVector2D HitPoint;
				if (!Player.ProjectWorldLocationToScreen(Target->Location + FVector(0.0, 0.0, 290.0), HitPoint))
				{
					continue;
				}
				const float Fade = FMath::Clamp(1.0f - Age / 0.46f, 0.0f, 1.0f);
				const FLinearColor HitColor(1.0f, 0.86f, 0.32f, Fade);
				DrawCombatRing(HUD, HitPoint, 18.0f + 62.0f * (Age / 0.46f), HitColor, 2.5f * Scale, 18);
				const FString Label = FString::Printf(TEXT("受击 -%.0f"), Event.Value);
				const float LabelScale = 0.62f * Scale;
				float LabelW = 0.0f, LabelH = 0.0f;
				HUD.GetTextSize(Label, LabelW, LabelH, Font, LabelScale);
				const float LabelX = HitPoint.X - LabelW * 0.5f;
				const float LabelY = HitPoint.Y - LabelH - 8.0f * Scale - Age * 54.0f;
				HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.72f * Fade), LabelX - 5.0f * Scale, LabelY - 2.0f, LabelW + 10.0f * Scale, LabelH + 4.0f);
				HUD.DrawText(Label, FLinearColor(HitColor.R, HitColor.G, HitColor.B, Fade), LabelX, LabelY, Font, LabelScale);
			}
			else if (Event.Type == ERTSCombatEventType::UnitDestroyed && Age <= 0.55f)
			{
				const FRTSCombatUnitSnapshot* Unit = FindCombatUnit(Snapshot, Event.SourceKey);
				if (!Unit)
				{
					continue;
				}
				FVector2D Center;
				if (!Player.ProjectWorldLocationToScreen(Unit->Location + FVector(0.0, 0.0, 200.0), Center))
				{
					continue;
				}
				const float Fade = FMath::Clamp(1.0f - Age / 0.55f, 0.0f, 1.0f);
				DrawCombatRing(HUD, Center, 20.0f + 86.0f * (Age / 0.55f), FLinearColor(1.0f, 0.42f, 0.26f, Fade), 3.0f * Scale, 22);
				DrawCombatRing(HUD, Center, 10.0f + 44.0f * (Age / 0.55f), FLinearColor(1.0f, 0.78f, 0.30f, 0.8f * Fade), 2.0f * Scale, 16);
			}
		}
	}

	if (Snapshot.bCaptureEnabled)
	{
		DrawCaptureZone(HUD, Player, Snapshot, Width, Height, Scale);
	}

	// 2) Small per-unit health and energy bars above each living combatant.
	const float BarWidth = 44.0f * Scale;
	const float HealthHeight = 5.0f * Scale;
	const float EnergyHeight = 3.0f * Scale;
	const float BarGap = 2.0f * Scale;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		if (!IsHudUnitVisible(Fog, Unit))
		{
			continue;
		}
		FVector2D Screen;
		if (!Player.ProjectWorldLocationToScreen(Unit.Location + FVector(0.0, 0.0, 408.0), Screen))
		{
			continue;
		}
		if (Screen.X < 0.0f || Screen.Y < 0.0f || Screen.X > Width || Screen.Y > Height)
		{
			continue;
		}
		const FLinearColor UnitColor = CombatGroupColor(Unit.GroupKey, Unit.Faction);
		const float BarX = Screen.X - BarWidth * 0.5f;
		const float BarY = Screen.Y;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.84f), BarX - 2.0f, BarY - 2.0f, BarWidth + 4.0f, HealthHeight + EnergyHeight + BarGap + 4.0f);
		const float HealthPct = Unit.MaxHealth > 0.0f ? FMath::Clamp(Unit.Health / Unit.MaxHealth, 0.0f, 1.0f) : 0.0f;
		HUD.DrawRect(FLinearColor(UnitColor.R, UnitColor.G, UnitColor.B, 0.98f), BarX, BarY, BarWidth * HealthPct, HealthHeight);
		const float EnergyPct = Unit.MaxEnergy > 0.0f ? FMath::Clamp(Unit.Energy / Unit.MaxEnergy, 0.0f, 1.0f) : 0.0f;
		const FLinearColor EnergyColor = Unit.bRecharging ? FLinearColor(1.0f, 0.72f, 0.20f, 0.98f) : FLinearColor(0.78f, 0.94f, 1.0f, 0.90f);
		HUD.DrawRect(EnergyColor, BarX, BarY + HealthHeight + BarGap, BarWidth * EnergyPct, EnergyHeight);
	}

	DrawEnemyGroupTags(HUD, Player, Snapshot, Fog, Width, Height, Scale, 190.0f * Scale);

	// 3) Faction counts, group status and a short event feed in a compact top-right panel.
	DrawCombatCoverPoints(HUD, Player, Snapshot, SelectedGroups, Width, Height, Scale);
	int32 G1Alive = 0, G1Total = 0, G2Alive = 0, G2Total = 0, G3Alive = 0, G3Total = 0, G4Alive = 0, G4Total = 0;
	int32 G5Alive = 0, G5Total = 0, G6Alive = 0, G6Total = 0, G7Alive = 0, G7Total = 0, G8Alive = 0, G8Total = 0, G9Alive = 0, G9Total = 0;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		const FString Key = Unit.GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1")))
		{
			++G1Total;
			if (Unit.bAlive) { ++G1Alive; }
		}
		else if (Key.EndsWith(TEXT("G2")))
		{
			++G2Total;
			if (Unit.bAlive) { ++G2Alive; }
		}
		else if (Key.EndsWith(TEXT("G3")))
		{
			++G3Total;
			if (Unit.bAlive) { ++G3Alive; }
		}
		else if (Key.EndsWith(TEXT("G4")))
		{
			++G4Total;
			if (Unit.bAlive) { ++G4Alive; }
		}
		else if (Key.EndsWith(TEXT("G5")))
		{
			++G5Total;
			if (Unit.bAlive) { ++G5Alive; }
		}
		else if (Key.EndsWith(TEXT("G6")))
		{
			++G6Total;
			if (Unit.bAlive) { ++G6Alive; }
		}
		else if (Key.EndsWith(TEXT("G7")))
		{
			++G7Total;
			if (Unit.bAlive) { ++G7Alive; }
		}
		else if (Key.EndsWith(TEXT("G8")))
		{
			++G8Total;
			if (Unit.bAlive) { ++G8Alive; }
		}
		else if (Key.EndsWith(TEXT("G9")))
		{
			++G9Total;
			if (Unit.bAlive) { ++G9Alive; }
		}
		else if (Unit.Faction == ERTSCombatFaction::Enemy)
		{
			++G2Total;
			if (Unit.bAlive) { ++G2Alive; }
		}
	}

	FString StateText = TEXT("交战中");
	FLinearColor StateColor = Mint;
	switch (Snapshot.Outcome)
	{
	case ERTSCombatOutcome::FriendlyVictory: StateText = TEXT("友方胜利"); StateColor = FLinearColor(0.34f, 1.0f, 0.62f); break;
	case ERTSCombatOutcome::EnemyVictory: StateText = TEXT("敌方胜利"); StateColor = FLinearColor(1.0f, 0.30f, 0.22f); break;
	case ERTSCombatOutcome::Draw: StateText = TEXT("平局"); StateColor = CombatAmber; break;
	default:
		if (Snapshot.bPaused) { StateText = TEXT("已暂停"); StateColor = CombatAmber; }
		else if (Snapshot.bBufferActive) { StateText = TEXT("备战缓冲"); StateColor = FLinearColor(0.45f, 0.85f, 1.0f); }
		break;
	}

	struct FPanelLine
	{
		FString Text;
		FLinearColor Color;
		FLinearColor Swatch;
		bool bHasSwatch = false;
	};
	TArray<FPanelLine> Lines;
	const auto AddLine = [&Lines](const FString& Text, const FLinearColor& Color, const FLinearColor& Swatch, bool bHasSwatch)
	{
		FPanelLine Line;
		Line.Text = Text;
		Line.Color = Color;
		Line.Swatch = Swatch;
		Line.bHasSwatch = bHasSwatch;
		Lines.Add(MoveTemp(Line));
	};

	AddLine(FString::Printf(TEXT("战斗  ·  %s  ·  %.1fs"), *StateText, Snapshot.ElapsedSeconds), StateColor, StateColor, false);
	if (Snapshot.bBufferActive && Snapshot.Outcome == ERTSCombatOutcome::Ongoing)
	{
		AddLine(FString::Printf(TEXT("缓冲倒计时  %.1f 秒"), Snapshot.BufferRemaining), FLinearColor(1.0f, 0.80f, 0.34f), CombatAmber, false);
	}
	if (Fog.bActive)
	{
		int32 FriendlyMinEnergy = 100;
		TArray<FString> VisiblePairs;
		for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
		{
			if (!Unit.bAlive || !IsHudUnitVisible(Fog, Unit))
			{
				continue;
			}
			if (Unit.Faction == ERTSCombatFaction::Friendly && Unit.MaxEnergy > 0.0f)
			{
				const int32 Pct = FMath::RoundToInt(100.0f * FMath::Clamp(Unit.Energy / Unit.MaxEnergy, 0.0f, 1.0f));
				FriendlyMinEnergy = FMath::Min(FriendlyMinEnergy, Pct);
			}
			if (Unit.bHasTarget && !Unit.TargetKey.IsNone())
			{
				const FRTSCombatUnitSnapshot* TargetUnit = FindCombatUnit(Snapshot, Unit.TargetKey);
				if (TargetUnit && TargetUnit->bAlive && IsHudUnitVisible(Fog, *TargetUnit))
				{
					FString PairA = Unit.UnitKey.ToString();
					FString PairB = TargetUnit->UnitKey.ToString();
					if (PairA > PairB) { Swap(PairA, PairB); }
					VisiblePairs.AddUnique(PairA + TEXT("|") + PairB);
				}
			}
		}
		const int32 VisibleG2 = FogGroupCount(Fog.VisibleByGroup, TEXT("G2"));
		const int32 LostG2 = FogGroupCount(Fog.LostByGroup, TEXT("G2"));
		const int32 VisibleG7 = FogGroupCount(Fog.VisibleByGroup, TEXT("G7"));
		const int32 LostG7 = FogGroupCount(Fog.LostByGroup, TEXT("G7"));
		const int32 VisibleG8 = FogGroupCount(Fog.VisibleByGroup, TEXT("G8"));
		const int32 LostG8 = FogGroupCount(Fog.LostByGroup, TEXT("G8"));
		const int32 VisibleG9 = FogGroupCount(Fog.VisibleByGroup, TEXT("G9"));
		const int32 LostG9 = FogGroupCount(Fog.LostByGroup, TEXT("G9"));
		AddLine(FString::Printf(TEXT("友方 %d/%d    敌方 可见 %d · 失联 %d"), Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Fog.VisibleEnemyCount, Fog.LostEnemyCount), FLinearColor(0.94f, 0.97f, 1.0f, 0.98f), FLinearColor::White, false);
		AddLine(FString::Printf(TEXT("G1 蓝队  %d/%d"), G1Alive, G1Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true);
		AddLine(FString::Printf(TEXT("G3 青队  %d/%d"), G3Alive, G3Total), FLinearColor(0.54f, 0.94f, 1.0f, 0.98f), CombatCyan, true);
		if (G4Total > 0) { AddLine(FString::Printf(TEXT("G4 增援  %d/%d"), G4Alive, G4Total), FLinearColor(1.0f, 0.86f, 0.52f, 0.98f), FLinearColor(1.0f, 0.76f, 0.34f), true); }
		if (G5Total > 0) { AddLine(FString::Printf(TEXT("G5 反甲  %d/%d"), G5Alive, G5Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true); }
		if (G6Total > 0) { AddLine(FString::Printf(TEXT("G6 装甲车  %d/%d"), G6Alive, G6Total), FLinearColor(0.46f, 0.72f, 1.0f, 0.98f), FLinearColor(0.03f, 0.36f, 0.95f, 1.0f), true); }
		AddLine(FString::Printf(TEXT("G2 红队  可见 %d · 失联 %d  ·  敌方"), VisibleG2, LostG2), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true);
		if (G7Total > 0 && VisibleG7 + LostG7 > 0) { AddLine(FString::Printf(TEXT("G7 装甲车  可见 %d · 失联 %d  ·  敌方"), VisibleG7, LostG7), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true); }
		if (G8Total > 0 && VisibleG8 + LostG8 > 0) { AddLine(FString::Printf(TEXT("G8  可见 %d · 失联 %d  ·  敌方"), VisibleG8, LostG8), FLinearColor(1.0f, 0.66f, 0.44f, 0.98f), FLinearColor(1.0f, 0.46f, 0.18f, 1.0f), true); }
		if (G9Total > 0 && VisibleG9 + LostG9 > 0) { AddLine(FString::Printf(TEXT("G9  可见 %d · 失联 %d  ·  敌方"), VisibleG9, LostG9), FLinearColor(1.0f, 0.82f, 0.42f, 0.98f), FLinearColor(1.0f, 0.66f, 0.16f, 1.0f), true); }
		AddLine(FString::Printf(TEXT("可见交火 %d 对  ·  友方最低能量 %d%%"), VisiblePairs.Num(), FriendlyMinEnergy), FLinearColor(0.86f, 0.92f, 0.96f, 0.96f), FLinearColor::White, false);
	}
	else
	{
		AddLine(FString::Printf(TEXT("友方 %d/%d    敌方 %d/%d"), Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Snapshot.EnemyAlive, Snapshot.EnemyTotal), FLinearColor(0.94f, 0.97f, 1.0f, 0.98f), FLinearColor::White, false);
		AddLine(FString::Printf(TEXT("G1 蓝队  %d/%d"), G1Alive, G1Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true);
		AddLine(FString::Printf(TEXT("G3 青队  %d/%d"), G3Alive, G3Total), FLinearColor(0.54f, 0.94f, 1.0f, 0.98f), CombatCyan, true);
		if (G4Total > 0) { AddLine(FString::Printf(TEXT("G4 增援  %d/%d"), G4Alive, G4Total), FLinearColor(1.0f, 0.86f, 0.52f, 0.98f), FLinearColor(1.0f, 0.76f, 0.34f), true); }
		if (G5Total > 0) { AddLine(FString::Printf(TEXT("G5 反甲  %d/%d"), G5Alive, G5Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true); }
		if (G6Total > 0) { AddLine(FString::Printf(TEXT("G6 装甲车  %d/%d"), G6Alive, G6Total), FLinearColor(0.46f, 0.72f, 1.0f, 0.98f), FLinearColor(0.03f, 0.36f, 0.95f, 1.0f), true); }
		AddLine(FString::Printf(TEXT("G2 红队  %d/%d  ·  敌方"), G2Alive, G2Total), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true);
		if (G7Total > 0) { AddLine(FString::Printf(TEXT("G7 装甲车  %d/%d  ·  敌方"), G7Alive, G7Total), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true); }
		if (G8Total > 0) { AddLine(FString::Printf(TEXT("G8  %d/%d  ·  敌方"), G8Alive, G8Total), FLinearColor(1.0f, 0.66f, 0.44f, 0.98f), FLinearColor(1.0f, 0.46f, 0.18f, 1.0f), true); }
		if (G9Total > 0) { AddLine(FString::Printf(TEXT("G9  %d/%d  ·  敌方"), G9Alive, G9Total), FLinearColor(1.0f, 0.82f, 0.42f, 0.98f), FLinearColor(1.0f, 0.66f, 0.16f, 1.0f), true); }
		AddLine(FString::Printf(TEXT("交火 %d 对  ·  射击 %d  ·  伤害 %.0f"), Snapshot.ActiveEngagements, Snapshot.TotalShotsFired, Snapshot.TotalDamageApplied), FLinearColor(0.86f, 0.92f, 0.96f, 0.96f), FLinearColor::White, false);
		AddLine(FString::Printf(TEXT("最低能量 %.0f%%  ·  掩体阻断 %d 对"), Snapshot.MinEnergyObserved, Snapshot.OccludedEnemyPairs), FLinearColor(0.80f, 0.88f, 0.94f, 0.94f), FLinearColor::White, false);
	}

	const int32 FeedStart = Lines.Num();
	int32 FeedCount = 0;
	for (int32 Index = Events.Num() - 1; Index >= 0 && FeedCount < 3; --Index)
	{
		const FRTSCombatEvent& Event = Events[Index];
		const float Age = static_cast<float>(Now - Event.TimeSeconds);
		if (Age < 0.0f || Age > 2.6f)
		{
			continue;
		}
		if (!IsHudEventVisible(Fog, Snapshot, Event))
		{
			continue;
		}
		FString Text;
		FLinearColor Color(0.90f, 0.94f, 0.98f, 1.0f);
		switch (Event.Type)
		{
		case ERTSCombatEventType::DamageApplied:
			Text = FString::Printf(TEXT("受击  %s  -%.0f"), *ShortCombatKey(Event.TargetKey), Event.Value);
			Color = FLinearColor(1.0f, 0.86f, 0.36f, 1.0f);
			break;
		case ERTSCombatEventType::UnitDestroyed:
			Text = FString::Printf(TEXT("击毁  %s"), *ShortCombatKey(Event.SourceKey));
			Color = FLinearColor(1.0f, 0.48f, 0.36f, 1.0f);
			break;
		case ERTSCombatEventType::EnergyDepleted:
			Text = FString::Printf(TEXT("能量低  %s 回充"), *ShortCombatKey(Event.SourceKey));
			Color = FLinearColor(0.76f, 0.85f, 0.95f, 1.0f);
			break;
		case ERTSCombatEventType::EnergyRecovered:
			Text = FString::Printf(TEXT("能量恢复  %s"), *ShortCombatKey(Event.SourceKey));
			Color = FLinearColor(0.62f, 1.0f, 0.86f, 1.0f);
			break;
		default:
			continue;
		}
		Color.A = FMath::Clamp(1.0f - (Age - 1.7f) / 0.9f, 0.25f, 1.0f);
		AddLine(Text, Color, Color, false);
		++FeedCount;
	}
	if (FeedCount == 0)
	{
		Lines.SetNum(FeedStart);
	}

	const float TextScale = 0.80f * Scale;
	float MaxTextW = 0.0f;
	float LineH = 0.0f;
	for (const FPanelLine& Line : Lines)
	{
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Line.Text, TextW, TextH, Font, TextScale);
		MaxTextW = FMath::Max(MaxTextW, TextW);
		LineH = FMath::Max(LineH, TextH);
	}
	const float PadX = 13.0f * Scale;
	const float PadY = 10.0f * Scale;
	const float RowGap = 4.0f * Scale;
	const float SwatchW = 10.0f * Scale;
	const float SwatchH = 10.0f * Scale;
	const float SwatchGap = 7.0f * Scale;
	const float PanelW = MaxTextW + SwatchW + SwatchGap + 2.0f * PadX;
	const float ExtraGap = FeedCount > 0 ? 8.0f * Scale : 0.0f;
	const float PanelH = 2.0f * PadY + LineH * Lines.Num() + RowGap * FMath::Max(0, Lines.Num() - 1) + ExtraGap;
	const float PanelX = Width - PanelW - 16.0f * Scale;
	const float PanelY = Height - PanelH - 16.0f * Scale;
	DrawTacticalMap(HUD, Font, Fog, Snapshot, Width, Height, PanelY);
	HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.88f), PanelX, PanelY, PanelW, PanelH);
	HUD.DrawRect(FLinearColor(StateColor.R, StateColor.G, StateColor.B, 0.95f), PanelX, PanelY, 4.0f * Scale, PanelH);
	HUD.DrawRect(FLinearColor(StateColor.R, StateColor.G, StateColor.B, 0.85f), PanelX, PanelY, PanelW, 2.5f * Scale);
	float CursorY = PanelY + PadY;
	for (int32 Index = 0; Index < Lines.Num(); ++Index)
	{
		if (FeedCount > 0 && Index == FeedStart)
		{
			HUD.DrawLine(PanelX + PadX, CursorY - RowGap * 0.5f, PanelX + PanelW - PadX, CursorY - RowGap * 0.5f, FLinearColor(0.32f, 0.44f, 0.52f, 0.65f), 1.0f);
			CursorY += ExtraGap;
		}
		const FPanelLine& Line = Lines[Index];
		float TextX = PanelX + PadX;
		if (Line.bHasSwatch)
		{
			HUD.DrawRect(Line.Swatch, TextX, CursorY + (LineH - SwatchH) * 0.5f, SwatchW, SwatchH);
			TextX += SwatchW + SwatchGap;
		}
		HUD.DrawText(Line.Text, Line.Color, TextX, CursorY, Font, TextScale);
		CursorY += LineH + RowGap;
	}

	// 3b) Selected-squad tactical status (suppression, morale, cover reservation/protection, retreat recovery, C/R hints).
	DrawCombatCommandPanel(HUD, Font, Snapshot, SelectedGroups, Tuning, Scale, Width, Height);

	if (Snapshot.bCaptureEnabled)
	{
		DrawCaptureScoreboard(HUD, Snapshot, Width, Height);
	}

	// 4) End-state banner, only after the simulation resolves.
	if (Snapshot.Outcome != ERTSCombatOutcome::Ongoing)
	{
		FString Title = TEXT("平局");
		FLinearColor Accent = CombatAmber;
		if (Snapshot.Outcome == ERTSCombatOutcome::FriendlyVictory)
		{
			Title = Snapshot.bCaptureEnabled ? TEXT("胜利") : TEXT("友方胜利");
			Accent = FLinearColor(0.34f, 1.0f, 0.62f);
		}
		else if (Snapshot.Outcome == ERTSCombatOutcome::EnemyVictory)
		{
			Title = Snapshot.bCaptureEnabled ? TEXT("失败") : TEXT("敌方胜利");
			Accent = FLinearColor(1.0f, 0.30f, 0.22f);
		}
		FString Subtitle;
		if (Snapshot.bCaptureEnabled)
		{
			Subtitle = FString::Printf(TEXT("%s  ·  蓝方 %.1f : %.1f 红方  ·  用时 %s"),
				*CaptureReasonChinese(Snapshot), Snapshot.FriendlyScore, Snapshot.EnemyScore, *FormatMatchClock(Snapshot.MatchTimeElapsed));
		}
		else if (Fog.bActive)
		{
			Subtitle = FString::Printf(TEXT("战斗结束  ·  友方 %d/%d  ·  敌方 可见 %d · 失联 %d  ·  %.1fs"),
				Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Fog.VisibleEnemyCount, Fog.LostEnemyCount, Snapshot.ElapsedSeconds);
		}
		else
		{
			Subtitle = FString::Printf(TEXT("战斗结束  ·  友方 %d/%d  ·  敌方 %d/%d  ·  %.1fs"),
				Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Snapshot.EnemyAlive, Snapshot.EnemyTotal, Snapshot.ElapsedSeconds);
		}
		const float TitleScale = FMath::Clamp(Height / 720.0f, 1.0f, 2.0f);
		const float SubScale = 0.52f * TitleScale;
		float TitleW = 0.0f, TitleH = 0.0f, SubW = 0.0f, SubH = 0.0f;
		HUD.GetTextSize(Title, TitleW, TitleH, Font, TitleScale);
		HUD.GetTextSize(Subtitle, SubW, SubH, Font, SubScale);
		const float BannerW = FMath::Max(TitleW, SubW) + 64.0f * Scale;
		const float BannerH = TitleH + SubH + 36.0f * Scale;
		const float BannerX = (Width - BannerW) * 0.5f;
		const float BannerY = Height * 0.27f;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.93f), BannerX, BannerY, BannerW, BannerH);
		HUD.DrawRect(Accent, BannerX, BannerY, BannerW, 3.0f * Scale);
		HUD.DrawRect(Accent, BannerX, BannerY + BannerH - 3.0f * Scale, BannerW, 3.0f * Scale);
		HUD.DrawText(Title, FLinearColor::White, BannerX + (BannerW - TitleW) * 0.5f, BannerY + 16.0f * Scale, Font, TitleScale);
		HUD.DrawText(Subtitle, FLinearColor(0.86f, 0.92f, 0.97f, 0.96f), BannerX + (BannerW - SubW) * 0.5f, BannerY + 16.0f * Scale + TitleH + 4.0f * Scale, Font, SubScale);
	}
}

#if !UE_BUILD_SHIPPING && !UE_BUILD_TEST
namespace
{
	void RunRTSMapProbeCommand(const TArray<FString>& /*Args*/, UWorld* World)
	{
		int32 Passed = 0;
		int32 Total = 0;
		auto Expect = [&](const TCHAR* Name, bool bOk, const FString& Detail)
		{
			++Total;
			if (bOk) { ++Passed; }
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSMapProbe] %s %s %s"),
				bOk ? TEXT("PASS") : TEXT("FAIL"), Name, *Detail), true, true,
				bOk ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("RTSMapProbe")));
		};
		APlayerController* Player = World ? World->GetFirstPlayerController() : nullptr;
		const URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (!World || !Player || !Simulation)
		{
			Expect(TEXT("live_context"), false, FString::Printf(TEXT("world=%d player=%d simulation=%d"), World ? 1 : 0, Player ? 1 : 0, Simulation ? 1 : 0));
			UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSMapProbe] FAIL %d/%d checks"), Passed, Total), true, true, FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSMapProbe")));
			return;
		}
		const FRTSFogGridInfo Grid = Simulation->GetFogGridInfo();
		const FIntPoint ProbeSizes[] = { FIntPoint(800, 360), FIntPoint(1280, 720), FIntPoint(1553, 846), FIntPoint(1920, 1080) };
		for (const FIntPoint& Size : ProbeSizes)
		{
			const int32 VW = Size.X;
			const int32 VH = Size.Y;
			const float S = TacticalMapScaleForHeight(VH);
			const float Bottom = VH - 180.0f * S; // Representative top of the status panel drawn after the map.
			const float QueueBottom = VH - TacticalMapQueueReserve(VH); // Worst-case long-queue bottom limit.
			FTacticalMapLayout Layout;
			const bool bQueueLayout = ComputeTacticalMapLayout(Grid, VW, VH, Bottom, QueueBottom, true, Layout);
			FTacticalMapLayout FreeLayout;
			const bool bFreeLayout = ComputeTacticalMapLayout(Grid, VW, VH, Bottom, 0.0f, false, FreeLayout);
			const FIntPoint CurrentViewport(VW, VH);
			const FVector2D Center = (Layout.Body.Min + Layout.Body.Max) * 0.5;
			bool bGeom = bQueueLayout && bFreeLayout && Layout.bValid && FreeLayout.bValid;
			if (bGeom)
			{
				const FVector2D BodySize = Layout.Body.GetSize();
				const FVector2D FreeBodySize = FreeLayout.Body.GetSize();
				bGeom = Layout.Viewport == CurrentViewport
					&& BodySize.X > 0.0 && BodySize.Y > 0.0
					&& Layout.Body.Min.X >= 0.0 && Layout.Body.Min.Y >= 0.0 && Layout.Body.Max.X <= VW && Layout.Body.Max.Y <= VH
					&& Layout.Panel.Min.X >= 0.0 && Layout.Panel.Min.Y >= 0.0 && Layout.Panel.Max.X <= VW && Layout.Panel.Max.Y <= VH
					&& Layout.Panel.Min.Y >= QueueBottom - 0.01f
					&& Layout.Panel.Max.Y <= Bottom + 0.01f
					&& FreeLayout.Panel.Max.Y <= Bottom + 0.01f
					&& FMath::Abs(BodySize.X / BodySize.Y - double(Grid.Width) / double(Grid.Height)) < 1e-4
					&& FreeBodySize.X >= BodySize.X - 0.01f;
			}
			FVector2D HitWorld = FVector2D::ZeroVector;
			bool bHit = bGeom && HitTacticalMapLayout(Layout, CurrentViewport, Center, &HitWorld) == RTSSelectionHUD::EMapHit::Ground;
			bool bRound = bHit;
			if (bRound)
			{
				const FVector2D Pts[] = {
					Center,
					Layout.Body.Min,
					Layout.Body.Max,
					Layout.Body.Min + (Layout.Body.Max - Layout.Body.Min) * 0.25,
					Layout.Body.Min + (Layout.Body.Max - Layout.Body.Min) * 0.75
				};
				for (const FVector2D& Point : Pts)
				{
					FVector2D World = FVector2D::ZeroVector;
					if (HitTacticalMapLayout(Layout, CurrentViewport, Point, &World) != RTSSelectionHUD::EMapHit::Ground)
					{
						bRound = false;
						break;
					}
					const FVector2D Back = Layout.Project(FVector(World.X, World.Y, 0.0));
					if (FMath::Abs(Back.X - Point.X) > 1e-3 || FMath::Abs(Back.Y - Point.Y) > 1e-3)
					{
						bRound = false;
						break;
					}
				}
			}
			if (bRound)
			{
				const FVector WorldCenter((Grid.WorldMinX + Grid.WorldMaxX) * 0.5, (Grid.WorldMinY + Grid.WorldMaxY) * 0.5, 0.0);
				const FVector2D Pixel = Layout.Project(WorldCenter);
				FVector2D BackWorld = FVector2D::ZeroVector;
				if (HitTacticalMapLayout(Layout, CurrentViewport, Pixel, &BackWorld) != RTSSelectionHUD::EMapHit::Ground
					|| FMath::Abs(BackWorld.X - WorldCenter.X) > Layout.UnitsPerPixel * 1e-2
					|| FMath::Abs(BackWorld.Y - WorldCenter.Y) > Layout.UnitsPerPixel * 1e-2)
				{
					bRound = false;
				}
			}
			bool bFrame = bGeom;
			if (bFrame)
			{
				const FVector2D FramePts[] = {
					FVector2D(Center.X, Layout.Body.Min.Y - Layout.Header * 0.5),
					FVector2D(Layout.Body.Min.X - Layout.Margin * 0.5, Center.Y),
					FVector2D(Layout.Body.Max.X + Layout.Margin * 0.5, Center.Y),
					FVector2D(Center.X, Layout.Body.Max.Y + Layout.Margin * 0.5),
					Layout.Panel.Min + FVector2D(0.5, 0.5)
				};
				for (const FVector2D& Point : FramePts)
				{
					const FVector2D Sentinel(12345.0, -54321.0);
					FVector2D Out = Sentinel;
					if (HitTacticalMapLayout(Layout, CurrentViewport, Point, &Out) != RTSSelectionHUD::EMapHit::Frame || Out != Sentinel)
					{
						bFrame = false;
						break;
					}
				}
			}
			bool bOutside = bGeom;
			if (bOutside)
			{
				const FVector2D OutsidePts[] = {
					Layout.Panel.Min - FVector2D(0.5, 0.5),
					Layout.Panel.Max + FVector2D(0.5, 0.5),
					FVector2D(Layout.Panel.Min.X - 1.0, Center.Y),
					FVector2D(Layout.Panel.Max.X + 1.0, Center.Y),
					FVector2D(0.0, 0.0)
				};
				for (const FVector2D& Point : OutsidePts)
				{
					if (HitTacticalMapLayout(Layout, CurrentViewport, Point, nullptr) != RTSSelectionHUD::EMapHit::Outside)
					{
						bOutside = false;
						break;
					}
				}
			}
			bool bResize = bGeom;
			if (bResize)
			{
				const FVector2D Sentinel(777.0, -888.0);
				FVector2D Out = Sentinel;
				const RTSSelectionHUD::EMapHit ChangedHit = HitTacticalMapLayout(Layout, FIntPoint(VW + 1, VH), Center, &Out);
				if (ChangedHit == RTSSelectionHUD::EMapHit::Ground || Out != Sentinel)
				{
					bResize = false;
				}
				if (HitTacticalMapLayout(Layout, FIntPoint(VW, VH + 1), Center, nullptr) == RTSSelectionHUD::EMapHit::Ground)
				{
					bResize = false;
				}
			}
			FTacticalMapLayout HiddenLayout;
			const bool bHiddenCompute = ComputeTacticalMapLayout(Grid, VW, VH, 8.0f, 0.0f, false, HiddenLayout);
			const bool bHidden = !bHiddenCompute && !HiddenLayout.bValid
				&& HitTacticalMapLayout(HiddenLayout, CurrentViewport, Center, nullptr) == RTSSelectionHUD::EMapHit::Outside;
			const bool bOk = bGeom && bHit && bRound && bFrame && bOutside && bResize && bHidden;
			const FVector2D BodySize = Layout.Body.GetSize();
			const FString Detail = FString::Printf(TEXT("body=(%.1f,%.1f)-(%.1f,%.1f) %.1fx%.1f panel=(%.1f,%.1f)-(%.1f,%.1f) queueBottom=%.1f bottom=%.1f geom=%d hit=%d round=%d frame=%d outside=%d resize=%d hidden=%d"),
				Layout.Body.Min.X, Layout.Body.Min.Y, Layout.Body.Max.X, Layout.Body.Max.Y, BodySize.X, BodySize.Y,
				Layout.Panel.Min.X, Layout.Panel.Min.Y, Layout.Panel.Max.X, Layout.Panel.Max.Y,
				QueueBottom, Bottom, bGeom ? 1 : 0, bHit ? 1 : 0, bRound ? 1 : 0, bFrame ? 1 : 0, bOutside ? 1 : 0, bResize ? 1 : 0, bHidden ? 1 : 0);
			const FString Name = FString::Printf(TEXT("viewport_%dx%d"), VW, VH);
			Expect(*Name, bOk, Detail);
		}

		int32 ViewWidth = 0, ViewHeight = 0;
		Player->GetViewportSize(ViewWidth, ViewHeight);
		const FIntPoint LiveViewport(ViewWidth, ViewHeight);
		const FTacticalMapLayout& Live = GMapLayout;
		bool bLiveOk = true;
		if (Live.bValid)
		{
			const FVector2D LiveCenter = (Live.Body.Min + Live.Body.Max) * 0.5;
			const bool bLiveGeom = Live.Owner.Get() == Player && Live.Viewport == LiveViewport
				&& Live.Body.Min.X >= 0.0 && Live.Body.Min.Y >= 0.0 && Live.Body.Max.X <= ViewWidth && Live.Body.Max.Y <= ViewHeight
				&& Live.Panel.Min.X >= 0.0 && Live.Panel.Min.Y >= 0.0 && Live.Panel.Max.X <= ViewWidth && Live.Panel.Max.Y <= ViewHeight
				&& Live.Panel.Max.Y <= Live.BottomLimit + 0.01f
				&& Live.Body.Max.X - Live.Body.Min.X > 0.0 && Live.Body.Max.Y - Live.Body.Min.Y > 0.0;
			FVector2D LiveWorld;
			const RTSSelectionHUD::EMapHit LiveHit = RTSSelectionHUD::HitTacticalMap(*Player, LiveCenter, &LiveWorld);
			bLiveOk = bLiveGeom && LiveHit == RTSSelectionHUD::EMapHit::Ground;
		}
		Expect(TEXT("live_layout"), bLiveOk, FString::Printf(TEXT("visible=%d owner=%d viewport=%dx%d layoutViewport=%dx%d body=(%.1f,%.1f)-(%.1f,%.1f) panel=(%.1f,%.1f)-(%.1f,%.1f) bottom=%.1f"),
			Live.bValid ? 1 : 0, Live.Owner.Get() == Player ? 1 : 0, ViewWidth, ViewHeight, Live.Viewport.X, Live.Viewport.Y,
			Live.Body.Min.X, Live.Body.Min.Y, Live.Body.Max.X, Live.Body.Max.Y,
			Live.Panel.Min.X, Live.Panel.Min.Y, Live.Panel.Max.X, Live.Panel.Max.Y, Live.BottomLimit));

		const FHudFogInfo& Fog = GetHudFogInfo(Player);
		const float MemorySeconds = Grid.MemorySeconds > 0.0f ? Grid.MemorySeconds : 6.0f;
		int32 LostEntries = 0;
		int32 ReportedPixels = 0;
		bool bMemoryOk = true;
		FString MemoryDetail;
		for (const FRTSFogMemoryEntry& Entry : Fog.Memory)
		{
			if (Entry.bCurrentlyVisible || Fog.VisibleEnemyKeys.Contains(Entry.UnitKey)) { continue; }
			const float Age = FMath::Max(0.0f, Entry.LastSeenAge);
			if (Age >= MemorySeconds) { continue; }
			++LostEntries;
			if (!Live.bValid)
			{
				if (MemoryDetail.Len() < 400) { MemoryDetail += FString::Printf(TEXT(" %s(world=(%.0f,%.0f) age=%.1f mapPx=hidden)"), *ShortCombatKey(Entry.UnitKey), Entry.LastSeenLocation.X, Entry.LastSeenLocation.Y, Age); }
				continue;
			}
			const FVector2D MapPixel = Live.Project(Entry.LastSeenLocation);
			const bool bInBody = Live.Body.IsInsideOrOn(MapPixel);
			if (!bInBody) { bMemoryOk = false; }
			++ReportedPixels;
			if (MemoryDetail.Len() < 400)
			{
				MemoryDetail += FString::Printf(TEXT(" %s(group=%s age=%.1f lastSeen=(%.0f,%.0f) mapPx=(%.1f,%.1f) inBody=%d)"), *ShortCombatKey(Entry.UnitKey), *Entry.GroupKey.ToString(), Age, Entry.LastSeenLocation.X, Entry.LastSeenLocation.Y, MapPixel.X, MapPixel.Y, bInBody ? 1 : 0);
			}
		}
		Expect(TEXT("memory_pixels"), bMemoryOk, FString::Printf(TEXT("lost=%d mapPixels=%d memorySeconds=%.1f%s"), LostEntries, ReportedPixels, MemorySeconds, MemoryDetail.IsEmpty() ? TEXT(" none") : *MemoryDetail));

		const bool bAll = Passed == Total;
		UKismetSystemLibrary::PrintString(World, FString::Printf(TEXT("[RTSMapProbe] %s %d/%d checks (shared layout/hit pure states + read-only live audit; live match untouched)"),
			bAll ? TEXT("PASS") : TEXT("FAIL"), Passed, Total), true, true,
			bAll ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 10.0f, FName(TEXT("RTSMapProbe")));
		if (!bAll)
		{
			UE_LOG(LogTemp, Error, TEXT("[RTSMapProbe] FAIL %d/%d checks"), Passed, Total);
		}
	}
}
static FAutoConsoleCommandWithWorldAndArgs GRTSMapProbeCommand(
	TEXT("RTS.MapProbe"),
	TEXT("Run non-shipping tactical map layout/hit acceptance probe (shared layout/hit + read-only live map audit)"),
	FConsoleCommandWithWorldAndArgsDelegate::CreateStatic(&RunRTSMapProbeCommand));
#endif

