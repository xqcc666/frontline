// Copyright Epic Games, Inc. All Rights Reserved.

#include "RTSGameMode.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "HAL/IConsoleManager.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "../Combat/RTSCombatSimulation.h"
#include "../Selection/RTSSelectionMember.h"
#include "../Player/RTSCameraPawn.h"
#include "../Player/RTSPlayerController.h"
#include "../Squads/RTSSquadMovementSubsystem.h"
#include "../Vehicles/RTSVehicleLab.h"

DEFINE_LOG_CATEGORY_STATIC(LogRTSEntry, Log, All);

static TAutoConsoleVariable<int32> CVarRTSP8Combat(
	TEXT("RTS.P8Combat"),
	1,
	TEXT("P8 first-mission units in Test_Combat: 1 = add G5 anti-armor squad, friendly G6 armored car and enemy G7 armored car alongside the original G1-G3 (23 units); 0 = original 18 units only (sampled at round start)."),
	ECVF_Default);

static TAutoConsoleVariable<int32> CVarRTSP9Squads(
	TEXT("RTS.P9Squads"),
	1,
	TEXT("P9 enemy standard infantry squads G8 (west) and G9 (north) in Test_Combat campaign mode (RTS.Capture=2, RTS.P8Combat=1): 1 = add 6 red infantry (29 units total); 0 = keep the original 23 units (sampled at round start)."),
	ECVF_Default);

namespace
{
	constexpr int32 FixtureGroupCount = 3;
	constexpr int32 MembersPerFixtureGroup = 6;
	const FLinearColor FixtureColors[FixtureGroupCount] =
	{
		{0.04f, 0.43f, 1.0f}, // Azure
		{1.0f, 0.28f, 0.018f}, // Amber
		{0.72f, 0.055f, 0.78f} // Orchid
	};

	FName MakeFixtureGroupKey(int32 GroupIndex)
	{
		return FName(*FString::Printf(TEXT("P01_02_Group_%02d"), GroupIndex + 1));
	}

	constexpr float CombatEntryBufferSeconds = 3.0f;
	constexpr float CombatTelemetryPeriod = 2.0f;
	const FName CombatGroupG1(TEXT("P02_Combat_G1"));
	const FName CombatGroupG2(TEXT("P02_Combat_G2"));
	const FName CombatGroupG3(TEXT("P02_Combat_G3"));
	const FName CombatGroupG5(TEXT("P02_Combat_G5"));
	const FName CombatGroupG6(TEXT("P02_Combat_G6"));
	const FName CombatGroupG7(TEXT("P02_Combat_G7"));
	const FName CombatGroupG8(TEXT("P02_Combat_G8"));
	const FName CombatGroupG9(TEXT("P02_Combat_G9"));
	const FLinearColor P8FriendlyBlue(0.04f, 0.43f, 1.0f);
	const FLinearColor P8VehicleFriendlyBlue(0.03f, 0.36f, 0.95f);
	const FLinearColor P8VehicleEnemyRed(1.0f, 0.10f, 0.06f);
	const FLinearColor P9EnemyRed(1.0f, 0.10f, 0.06f);

	const TCHAR* OutcomeLabel(ERTSCombatOutcome Outcome)
	{
		switch (Outcome)
		{
		case ERTSCombatOutcome::FriendlyVictory: return TEXT("FriendlyVictory");
		case ERTSCombatOutcome::EnemyVictory: return TEXT("EnemyVictory");
		case ERTSCombatOutcome::Draw: return TEXT("Draw");
		default: return TEXT("Ongoing");
		}
	}

	const TCHAR* EventLabel(ERTSCombatEventType Type)
	{
		switch (Type)
		{
		case ERTSCombatEventType::ScenarioStart: return TEXT("ScenarioStart");
		case ERTSCombatEventType::BufferStart: return TEXT("BufferStart");
		case ERTSCombatEventType::BufferEnd: return TEXT("BufferEnd");
		case ERTSCombatEventType::TargetAcquired: return TEXT("TargetAcquired");
		case ERTSCombatEventType::FirePulse: return TEXT("FirePulse");
		case ERTSCombatEventType::EnergyDepleted: return TEXT("EnergyDepleted");
		case ERTSCombatEventType::EnergyRecovered: return TEXT("EnergyRecovered");
		case ERTSCombatEventType::DamageApplied: return TEXT("DamageApplied");
		case ERTSCombatEventType::UnitDestroyed: return TEXT("UnitDestroyed");
		case ERTSCombatEventType::Victory: return TEXT("Victory");
		case ERTSCombatEventType::Defeat: return TEXT("Defeat");
		case ERTSCombatEventType::Draw: return TEXT("Draw");
		case ERTSCombatEventType::Cleanup: return TEXT("Cleanup");
		default: return TEXT("Event");
		}
	}

	// P6 outpost exterior: open-top three-wall solid bunker (N/S/E walls with shooting windows) + west (-X) lift door.
	// Solid walls, door posts and the closed door panel block ECC_WorldStatic queries (QueryOnly); base, trims, guides,
	// slot rings and mast stay non-colliding. All components keep navigation disabled.
	void SpawnCampaignOutpostDecor(UWorld* World, const FRTSGarrisonSnapshot& Garrison)
	{
		if (!World || !Garrison.bEnabled || Garrison.SlotLocations.IsEmpty())
		{
			return;
		}
		UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
		UStaticMesh* CylinderMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
		UStaticMesh* SphereMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
		UMaterialInterface* BaseMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
		if (!CubeMesh || !CylinderMesh || !SphereMesh || !BaseMaterial)
		{
			UE_LOG(LogRTSEntry, Warning, TEXT("[P6Outpost] basic shape assets unavailable"));
			return;
		}
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (It->ActorHasTag(FName(TEXT("P6OutpostDecor"))))
			{
				return;
			}
		}
		const FVector Origin = Garrison.Center;
		FActorSpawnParameters Params;
		Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		Params.Name = FName(TEXT("P6_OutpostDecor"));
		AActor* Actor = World->SpawnActor<AActor>(AActor::StaticClass(), FTransform(Origin), Params);
		if (!Actor)
		{
			UE_LOG(LogRTSEntry, Warning, TEXT("[P6Outpost] decor actor spawn failed"));
			return;
		}
		Actor->SetFlags(RF_Transient);
		Actor->Tags.Add(FName(TEXT("P6OutpostDecor")));
		Actor->SetCanBeDamaged(false);
		Actor->SetActorEnableCollision(true);
		USceneComponent* Root = NewObject<USceneComponent>(Actor, TEXT("P6OutpostRoot"), RF_Transient);
		if (!Root)
		{
			Actor->Destroy();
			return;
		}
		Root->SetMobility(EComponentMobility::Movable);
		Root->SetCanEverAffectNavigation(false);
		Actor->SetRootComponent(Root);
		Actor->AddInstanceComponent(Root);
		Root->RegisterComponent();
		Actor->SetActorLocation(Origin);

		const auto MakeMaterial = [Actor, BaseMaterial](const FLinearColor& Color) -> UMaterialInstanceDynamic*
		{
			UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(BaseMaterial, Actor);
			if (Material)
			{
				Material->SetVectorParameterValue(FName(TEXT("Color")), Color);
			}
			return Material;
		};
		UMaterialInstanceDynamic* MatBase = MakeMaterial(FLinearColor(0.012f, 0.035f, 0.085f));
		UMaterialInstanceDynamic* MatPad = MakeMaterial(FLinearColor(0.03f, 0.105f, 0.20f));
		UMaterialInstanceDynamic* MatWall = MakeMaterial(FLinearColor(0.055f, 0.18f, 0.30f));
		UMaterialInstanceDynamic* MatCap = MakeMaterial(FLinearColor(0.10f, 0.30f, 0.44f));
		UMaterialInstanceDynamic* MatGold = MakeMaterial(FLinearColor(1.0f, 0.62f, 0.16f));
		UMaterialInstanceDynamic* MatMint = MakeMaterial(FLinearColor(0.10f, 0.86f, 0.66f));
		UMaterialInstanceDynamic* MatPost = MakeMaterial(FLinearColor(0.012f, 0.035f, 0.085f));
		UMaterialInstanceDynamic* MatDoor = MakeMaterial(FLinearColor(0.075f, 0.13f, 0.19f));
		UMaterialInstanceDynamic* MatRib = MakeMaterial(FLinearColor(0.16f, 0.38f, 0.52f));
		UMaterialInstanceDynamic* MatLamp = MakeMaterial(FLinearColor(1.0f, 0.06f, 0.03f));
		if (!MatBase || !MatPad || !MatWall || !MatCap || !MatGold || !MatMint || !MatPost || !MatDoor || !MatRib || !MatLamp)
		{
			Actor->Destroy();
			return;
		}
		const FName DoorSliderTag(TEXT("P6OutpostDoorSlider"));
		const FName DoorPanelTag(TEXT("P6OutpostDoorPanel"));
		const FName DoorLampTag(TEXT("P6OutpostDoorLamp"));
		int32 PartCount = 0;
		const auto AddPartOn = [Actor, &PartCount](USceneComponent* Parent, UStaticMesh* Mesh, UMaterialInterface* Material,
			const FVector& Location, const FRotator& Rotation, const FVector& Scale,
			bool bSolidCollision, FName ComponentName, FName ComponentTag) -> UStaticMeshComponent*
		{
			if (!Parent || !Mesh || !Material)
			{
				return nullptr;
			}
			UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(Actor, ComponentName, RF_Transient);
			if (!Component)
			{
				return nullptr;
			}
			Component->SetMobility(EComponentMobility::Movable);
			Component->SetupAttachment(Parent);
			Component->SetStaticMesh(Mesh);
			Component->SetMaterial(0, Material);
			if (bSolidCollision)
			{
				Component->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
				Component->SetCollisionObjectType(ECC_WorldStatic);
				Component->SetCollisionResponseToAllChannels(ECR_Block);
			}
			else
			{
				Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			}
			Component->SetGenerateOverlapEvents(false);
			Component->SetCanEverAffectNavigation(false);
			Component->SetCastShadow(true);
			if (!ComponentTag.IsNone())
			{
				Component->ComponentTags.Add(ComponentTag);
			}
			Component->SetRelativeLocationAndRotation(Location, Rotation);
			Component->SetRelativeScale3D(Scale);
			Actor->AddInstanceComponent(Component);
			Component->RegisterComponent();
			++PartCount;
			return Component;
		};
		const auto AddPart = [&AddPartOn, Root](UStaticMesh* Mesh, UMaterialInterface* Material, const FVector& Location, const FRotator& Rotation, const FVector& Scale)
		{
			AddPartOn(Root, Mesh, Material, Location, Rotation, Scale, false, NAME_None, NAME_None);
		};

		const float HX = FMath::Max(200.0f, Garrison.HalfWidth);
		const float HY = FMath::Max(200.0f, Garrison.HalfHeight);
		const float BaseTop = 10.0f;

		// Tiered base: deep outer curb + lighter inner pad, kept flush with the ground plane (never collides).
		AddPart(CubeMesh, MatBase, FVector(0.0, 0.0, 3.0), FRotator::ZeroRotator, FVector(2.0 * HX / 100.0, 2.0 * HY / 100.0, 0.06));
		AddPart(CubeMesh, MatPad, FVector(0.0, 0.0, 8.0), FRotator::ZeroRotator, FVector((2.0 * HX - 60.0) / 100.0, (2.0 * HY - 60.0) / 100.0, 0.04));

		// Solid perimeter: thick 40 cm walls, top at Z=250 (240 cm above the pad), 130 cm sill under shooting windows (band 130..195).
		const float WallT = 40.0f;
		const float WallCenterX = HX - 35.0f;
		const float WallCenterY = HY - 35.0f;
		const float SillTop = 130.0f;
		const float WindowTop = 195.0f;
		const float WallTop = 250.0f;
		const float CapH = 6.0f;
		const float CapZ = WallTop + CapH * 0.5f;
		const float WallSpanX = WallCenterX + WallT * 0.5f;
		const float EastHalfY = WallCenterY - WallT * 0.5f;
		const float WindowWidth = 160.0f;

		const auto AddWallX = [&](float CenterY, float MinX, float MaxX, float ZMin, float ZMax)
		{
			const float Len = MaxX - MinX;
			if (Len < 1.0f || ZMax <= ZMin)
			{
				return;
			}
			AddPartOn(Root, CubeMesh, MatWall, FVector((MinX + MaxX) * 0.5f, CenterY, (ZMin + ZMax) * 0.5f), FRotator::ZeroRotator,
				FVector(Len / 100.0, WallT / 100.0, (ZMax - ZMin) / 100.0), true, NAME_None, NAME_None);
		};
		const auto AddWallY = [&](float CenterX, float MinY, float MaxY, float ZMin, float ZMax)
		{
			const float Len = MaxY - MinY;
			if (Len < 1.0f || ZMax <= ZMin)
			{
				return;
			}
			AddPartOn(Root, CubeMesh, MatWall, FVector(CenterX, (MinY + MaxY) * 0.5f, (ZMin + ZMax) * 0.5f), FRotator::ZeroRotator,
				FVector(WallT / 100.0, Len / 100.0, (ZMax - ZMin) / 100.0), true, NAME_None, NAME_None);
		};
		const auto AddShootingWindowBandX = [&](float CenterY, float MinX, float MaxX, int32 WindowCount)
		{
			const float Pier = ((MaxX - MinX) - WindowCount * WindowWidth) / static_cast<float>(WindowCount + 1);
			float Cursor = MinX;
			for (int32 Index = 0; Index <= WindowCount; ++Index)
			{
				AddWallX(CenterY, Cursor, Cursor + Pier, SillTop, WindowTop);
				Cursor += Pier + WindowWidth;
			}
		};
		const auto AddShootingWindowBandY = [&](float CenterX, float MinY, float MaxY, int32 WindowCount)
		{
			const float Pier = ((MaxY - MinY) - WindowCount * WindowWidth) / static_cast<float>(WindowCount + 1);
			float Cursor = MinY;
			for (int32 Index = 0; Index <= WindowCount; ++Index)
			{
				AddWallY(CenterX, Cursor, Cursor + Pier, SillTop, WindowTop);
				Cursor += Pier + WindowWidth;
			}
		};

		// North/South walls (along X): full lower sill wall, full lintel, piers between 3 shooting windows per side.
		for (int32 SideIndex = 0; SideIndex < 2; ++SideIndex)
		{
			const float CenterY = (SideIndex == 0 ? -1.0f : 1.0f) * WallCenterY;
			AddWallX(CenterY, -WallSpanX, WallSpanX, BaseTop, SillTop);
			AddWallX(CenterY, -WallSpanX, WallSpanX, WindowTop, WallTop);
			AddShootingWindowBandX(CenterY, -WallSpanX, WallSpanX, 3);
			AddPart(CubeMesh, MatCap, FVector(0.0, CenterY, CapZ), FRotator::ZeroRotator, FVector((2.0 * WallSpanX + 30.0) / 100.0, (WallT + 12.0) / 100.0, CapH / 100.0));
		}
		// East wall (along Y): 2 shooting windows, abutting the N/S walls.
		AddWallY(WallCenterX, -EastHalfY, EastHalfY, BaseTop, SillTop);
		AddWallY(WallCenterX, -EastHalfY, EastHalfY, WindowTop, WallTop);
		AddShootingWindowBandY(WallCenterX, -EastHalfY, EastHalfY, 2);
		AddPart(CubeMesh, MatCap, FVector(WallCenterX, 0.0, CapZ), FRotator::ZeroRotator, FVector((WallT + 12.0) / 100.0, 2.0 * (WallCenterY - (WallT + 12.0) * 0.5f) / 100.0, CapH / 100.0));

		// West (-X) door assembly: center local (-615, 0) => world (-815, -2450); clear opening 790 cm between posts.
		const float DoorX = -WallCenterX;
		const float DoorHalfClear = 395.0f;
		const float PostWidth = 50.0f;
		const float PostDepth = 50.0f;
		const float PostTop = 258.0f;
		const float PostCenterY = DoorHalfClear + PostWidth * 0.5f;
		const float DoorPanelBottom = 12.0f;
		const float DoorPanelHeight = 220.0f;
		const float DoorPanelThickness = 18.0f;
		const float DoorPanelWidth = 784.0f;
		const float DoorClosedCenterZ = DoorPanelBottom + DoorPanelHeight * 0.5f;
		const float DoorSlideDistance = 242.0f;

		// Door slider: carries the whole panel (panel + bands + ribs) down; closed by default at relative Z = 122.
		USceneComponent* DoorSlider = NewObject<USceneComponent>(Actor, FName(TEXT("P6OutpostDoorSlider")), RF_Transient);
		if (!DoorSlider)
		{
			Actor->Destroy();
			return;
		}
		DoorSlider->SetMobility(EComponentMobility::Movable);
		DoorSlider->SetupAttachment(Root);
		DoorSlider->SetCanEverAffectNavigation(false);
		DoorSlider->ComponentTags.Add(DoorSliderTag);
		DoorSlider->SetRelativeLocation(FVector(DoorX, 0.0f, DoorClosedCenterZ));
		Actor->AddInstanceComponent(DoorSlider);
		DoorSlider->RegisterComponent();

		// Door panel (solid, QueryOnly WorldStatic) with prominent yellow bands and vertical ribs.
		AddPartOn(DoorSlider, CubeMesh, MatDoor, FVector(0.0, 0.0, 0.0), FRotator::ZeroRotator,
			FVector(DoorPanelThickness / 100.0, DoorPanelWidth / 100.0, DoorPanelHeight / 100.0), true, FName(TEXT("P6OutpostDoorPanel")), DoorPanelTag);
		AddPartOn(DoorSlider, CubeMesh, MatGold, FVector(0.0, 0.0, 54.0), FRotator::ZeroRotator, FVector(0.24, DoorPanelWidth / 100.0, 0.40), false, NAME_None, NAME_None);
		AddPartOn(DoorSlider, CubeMesh, MatGold, FVector(0.0, 0.0, -60.0), FRotator::ZeroRotator, FVector(0.24, DoorPanelWidth / 100.0, 0.18), false, NAME_None, NAME_None);
		for (int32 FaceIndex = 0; FaceIndex < 2; ++FaceIndex)
		{
			const float FaceSign = FaceIndex == 0 ? -1.0f : 1.0f;
			const float RibX = FaceSign * (DoorPanelThickness * 0.5f + 2.5f);
			for (int32 RibIndex = 0; RibIndex < 4; ++RibIndex)
			{
				const float RibY = (RibIndex < 2 ? -1.0f : 1.0f) * (RibIndex % 2 == 0 ? 300.0f : 120.0f);
				AddPartOn(DoorSlider, CubeMesh, MatRib, FVector(RibX, RibY, -4.0), FRotator::ZeroRotator, FVector(0.05, 0.16, 2.04), false, NAME_None, NAME_None);
			}
		}

		// Door posts with yellow warning sleeves and gold top caps; lamps on both faces of every post.
		for (int32 SideIndex = 0; SideIndex < 2; ++SideIndex)
		{
			const float SideSign = SideIndex == 0 ? -1.0f : 1.0f;
			const float PostY = SideSign * PostCenterY;
			AddPartOn(Root, CubeMesh, MatPost, FVector(DoorX, PostY, (BaseTop + PostTop) * 0.5f), FRotator::ZeroRotator,
				FVector(PostDepth / 100.0, PostWidth / 100.0, (PostTop - BaseTop) / 100.0), true, NAME_None, NAME_None);
			const float StripeZ[3] = {70.0f, 130.0f, 190.0f};
			for (int32 StripeIndex = 0; StripeIndex < 3; ++StripeIndex)
			{
				AddPartOn(Root, CubeMesh, MatGold, FVector(DoorX, PostY, StripeZ[StripeIndex]), FRotator::ZeroRotator,
					FVector((PostDepth + 4.0) / 100.0, (PostWidth + 4.0) / 100.0, 0.26), false, NAME_None, NAME_None);
			}
			AddPartOn(Root, CubeMesh, MatGold, FVector(DoorX, PostY, PostTop + 2.5f), FRotator::ZeroRotator,
				FVector((PostDepth + 6.0) / 100.0, (PostWidth + 6.0) / 100.0, 0.05), false, NAME_None, NAME_None);
			for (int32 FaceIndex = 0; FaceIndex < 2; ++FaceIndex)
			{
				const float FaceSign = FaceIndex == 0 ? -1.0f : 1.0f;
				const float LampX = DoorX + FaceSign * (PostDepth * 0.5f + 6.0f);
				const FName LampName(*FString::Printf(TEXT("P6OutpostDoorLamp_%s%s"), SideSign < 0.0f ? TEXT("N") : TEXT("S"), FaceSign < 0.0f ? TEXT("W") : TEXT("E")));
				AddPartOn(Root, SphereMesh, MatLamp, FVector(LampX, PostY, 226.0f), FRotator::ZeroRotator, FVector(0.30, 0.30, 0.30), false, LampName, DoorLampTag);
			}
		}

		// Door header (non-colliding) + yellow top strip so the doorway reads from a top-down view.
		AddPart(CubeMesh, MatPost, FVector(DoorX, 0.0, 245.0), FRotator::ZeroRotator, FVector(0.42, 8.88, 0.22));
		AddPart(CubeMesh, MatGold, FVector(DoorX, 0.0, 258.0), FRotator::ZeroRotator, FVector(0.30, 7.88, 0.06));

		// Threshold plate + flush floor guide lanes on the pad (never collides).
		AddPart(CubeMesh, MatGold, FVector(DoorX, 0.0, BaseTop + 0.8f), FRotator::ZeroRotator, FVector(0.30, 7.60, 0.016));
		AddPart(CubeMesh, MatMint, FVector(-520.0, 150.0, BaseTop + 1.2f), FRotator::ZeroRotator, FVector(1.40, 0.10, 0.024));
		AddPart(CubeMesh, MatMint, FVector(-520.0, -150.0, BaseTop + 1.2f), FRotator::ZeroRotator, FVector(1.40, 0.10, 0.024));
		AddPart(CubeMesh, MatGold, FVector(-520.0, 0.0, BaseTop + 1.2f), FRotator::ZeroRotator, FVector(1.40, 0.14, 0.024));

		// Six garrison slot landmarks from the live snapshot; flat frames stay below soldier footing (never collides).
		for (const FVector& Slot : Garrison.SlotLocations)
		{
			const FVector Local = Slot - Origin;
			const float RingZ = BaseTop + 1.2f;
			const float Outer = 118.0f;
			const float Strip = 10.0f;
			const float Side = (Outer - Strip) * 0.5f;
			AddPart(CubeMesh, MatMint, FVector(Local.X, Local.Y + Side, RingZ), FRotator::ZeroRotator, FVector(Outer / 100.0, Strip / 100.0, 0.024));
			AddPart(CubeMesh, MatMint, FVector(Local.X, Local.Y - Side, RingZ), FRotator::ZeroRotator, FVector(Outer / 100.0, Strip / 100.0, 0.024));
			AddPart(CubeMesh, MatMint, FVector(Local.X + Side, Local.Y, RingZ), FRotator::ZeroRotator, FVector(Strip / 100.0, (Outer - 2.0 * Strip) / 100.0, 0.024));
			AddPart(CubeMesh, MatMint, FVector(Local.X - Side, Local.Y, RingZ), FRotator::ZeroRotator, FVector(Strip / 100.0, (Outer - 2.0 * Strip) / 100.0, 0.024));
			AddPart(CubeMesh, MatGold, FVector(Local.X, Local.Y, BaseTop + 1.3f), FRotator(0.0, 45.0, 0.0), FVector(0.16, 0.16, 0.026));
		}

		// One communication mast with warm-gold collars, crossarms and a mint signal lamp (kept inside the wall inner faces).
		const float MastX = HX - 105.0f;
		const float MastY = HY - 105.0f;
		AddPart(CylinderMesh, MatPad, FVector(MastX, MastY, BaseTop + 7.0f), FRotator::ZeroRotator, FVector(0.50, 0.50, 0.14));
		AddPart(CylinderMesh, MatPost, FVector(MastX, MastY, BaseTop + 240.0f), FRotator::ZeroRotator, FVector(0.16, 0.16, 4.80));
		AddPart(CylinderMesh, MatGold, FVector(MastX, MastY, BaseTop + 100.0f), FRotator::ZeroRotator, FVector(0.38, 0.38, 0.10));
		AddPart(CylinderMesh, MatGold, FVector(MastX, MastY, BaseTop + 350.0f), FRotator::ZeroRotator, FVector(0.38, 0.38, 0.10));
		AddPart(CubeMesh, MatGold, FVector(MastX, MastY, BaseTop + 420.0f), FRotator(0.0, 25.0, 0.0), FVector(0.96, 0.06, 0.06));
		AddPart(CubeMesh, MatGold, FVector(MastX, MastY, BaseTop + 420.0f), FRotator(0.0, -65.0, 0.0), FVector(0.96, 0.06, 0.06));
		AddPart(SphereMesh, MatMint, FVector(MastX, MastY, BaseTop + 492.0f), FRotator::ZeroRotator, FVector(0.28, 0.28, 0.28));

		// Read-only build self-check via ECC_WorldStatic queries; restores the default closed state before returning.
		FCollisionQueryParams ProbeQuery(SCENE_QUERY_STAT(P6OutpostBuildProbe), false);
		const FCollisionObjectQueryParams WorldStaticQuery(ECC_WorldStatic);
		const auto TraceHitsActor = [World, Actor, &ProbeQuery, &WorldStaticQuery](const FVector& Start, const FVector& End) -> bool
		{
			FHitResult Hit;
			return World->LineTraceSingleByObjectType(Hit, Start, End, WorldStaticQuery, ProbeQuery) && Hit.GetActor() == Actor;
		};
		const bool bClosedBlocks = TraceHitsActor(Origin + FVector(-760.0, 0.0, 90.0), Origin + FVector(-520.0, 0.0, 90.0));
		const bool bLowerWallSolid = TraceHitsActor(Origin + FVector(0.0, -380.0, 70.0), Origin + FVector(0.0, -560.0, 70.0));
		const bool bWindowBandOpen = !TraceHitsActor(Origin + FVector(0.0, -380.0, 160.0), Origin + FVector(0.0, -560.0, 160.0));
		const bool bEastWallSolid = TraceHitsActor(Origin + FVector(460.0, 0.0, 70.0), Origin + FVector(720.0, 0.0, 70.0));
		FHitResult PostHitNeg;
		FHitResult PostHitPos;
		const bool bPostNeg = World->LineTraceSingleByObjectType(PostHitNeg, Origin + FVector(DoorX, 0.0, 242.0), Origin + FVector(DoorX, -520.0, 242.0), WorldStaticQuery, ProbeQuery) && PostHitNeg.GetActor() == Actor;
		const bool bPostPos = World->LineTraceSingleByObjectType(PostHitPos, Origin + FVector(DoorX, 0.0, 242.0), Origin + FVector(DoorX, 520.0, 242.0), WorldStaticQuery, ProbeQuery) && PostHitPos.GetActor() == Actor;
		const float ClearWidth = (bPostNeg && bPostPos) ? static_cast<float>(PostHitPos.ImpactPoint.Y - PostHitNeg.ImpactPoint.Y) : 0.0f;
		const bool bClearWidthOk = FMath::Abs(ClearWidth - 2.0f * DoorHalfClear) <= 2.0f;
		const bool bOpenedCall = ARTSGameMode::ApplyCampaignOutpostDoor(Actor, 1.0f);
		const float OpenedAlpha = ARTSGameMode::GetCampaignOutpostDoorOpen(World);
		const bool bOpenPasses = bOpenedCall && !TraceHitsActor(Origin + FVector(-760.0, 0.0, 90.0), Origin + FVector(-520.0, 0.0, 90.0));
		const bool bClosedCall = ARTSGameMode::ApplyCampaignOutpostDoor(Actor, 0.0f);
		const float ClosedAlpha = ARTSGameMode::GetCampaignOutpostDoorOpen(World);
		const bool bClosedAgain = bClosedCall && TraceHitsActor(Origin + FVector(-760.0, 0.0, 90.0), Origin + FVector(-520.0, 0.0, 90.0));
		const bool bDefaultClosed = FMath::IsNearlyZero(ClosedAlpha, 0.001f);
		const bool bBuildPass = bClosedBlocks && bLowerWallSolid && bWindowBandOpen && bEastWallSolid && bClearWidthOk && bOpenPasses && bClosedAgain && bDefaultClosed;
		const FString Report = FString::Printf(
			TEXT("[P6Outpost] build %s parts=%d center=(%.0f,%.0f,%.0f) wallTopZ=%.0f sill=%.0f winTop=%.0f door=(%.0f,%.0f) clearW=%.0f panelH=%.0f closedBlocks=%d openPasses=%d wallSolid=%d windowOpen=%d clearOk=%d alphaOpen=%.2f alphaClosed=%.2f"),
			bBuildPass ? TEXT("PASS") : TEXT("FAIL"), PartCount, Origin.X, Origin.Y, Origin.Z, WallTop, SillTop, WindowTop,
			Origin.X + DoorX, Origin.Y, ClearWidth, DoorPanelHeight,
			bClosedBlocks ? 1 : 0, bOpenPasses ? 1 : 0, (bLowerWallSolid && bEastWallSolid) ? 1 : 0, bWindowBandOpen ? 1 : 0, bClearWidthOk ? 1 : 0,
			OpenedAlpha, ClosedAlpha);
		UE_LOG(LogRTSEntry, Display, TEXT("%s"), *Report);
		UKismetSystemLibrary::PrintString(World, Report, false, true, bBuildPass ? FLinearColor(0.35f, 1.0f, 0.65f) : FLinearColor(1.0f, 0.25f, 0.2f), 8.0f, FName(TEXT("P6Outpost")));
	}
}

AActor* ARTSGameMode::FindCampaignOutpost(const UObject* WorldContextObject)
{
	UWorld* World = WorldContextObject ? WorldContextObject->GetWorld() : nullptr;
	if (!World || !World->IsGameWorld())
	{
		return nullptr;
	}
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (It->ActorHasTag(FName(TEXT("P6OutpostDecor"))))
		{
			return *It;
		}
	}
	return nullptr;
}

bool ARTSGameMode::ApplyCampaignOutpostDoor(AActor* Outpost, float OpenAlpha)
{
	if (!IsValid(Outpost))
	{
		return false;
	}
	USceneComponent* Slider = Outpost->FindComponentByTag<USceneComponent>(FName(TEXT("P6OutpostDoorSlider")));
	UStaticMeshComponent* Panel = Outpost->FindComponentByTag<UStaticMeshComponent>(FName(TEXT("P6OutpostDoorPanel")));
	if (!Slider || !Panel)
	{
		return false;
	}
	const float Alpha = FMath::Clamp(OpenAlpha, 0.0f, 1.0f);
	constexpr float ClosedCenterZ = 122.0f;
	constexpr float SlideDistance = 242.0f;
	FVector SliderLocation = Slider->GetRelativeLocation();
	SliderLocation.Z = ClosedCenterZ - SlideDistance * Alpha;
	Slider->SetRelativeLocation(SliderLocation, false, nullptr, ETeleportType::TeleportPhysics);
	Panel->SetCollisionEnabled(Alpha >= 0.999f ? ECollisionEnabled::NoCollision : ECollisionEnabled::QueryOnly);
	const FLinearColor LampColor = Alpha <= 0.001f ? FLinearColor(1.0f, 0.06f, 0.03f)
		: (Alpha >= 0.999f ? FLinearColor(0.10f, 0.86f, 0.66f) : FLinearColor(1.0f, 0.62f, 0.16f));
	const TArray<UActorComponent*> Lamps = Outpost->GetComponentsByTag(UStaticMeshComponent::StaticClass(), FName(TEXT("P6OutpostDoorLamp")));
	for (UActorComponent* Component : Lamps)
	{
		if (UStaticMeshComponent* Lamp = Cast<UStaticMeshComponent>(Component))
		{
			const int32 MaterialCount = Lamp->GetNumMaterials();
			for (int32 MaterialIndex = 0; MaterialIndex < MaterialCount; ++MaterialIndex)
			{
				if (UMaterialInstanceDynamic* LampMaterial = Cast<UMaterialInstanceDynamic>(Lamp->GetMaterial(MaterialIndex)))
				{
					LampMaterial->SetVectorParameterValue(FName(TEXT("Color")), LampColor);
				}
			}
		}
	}
	return true;
}

bool ARTSGameMode::SetCampaignOutpostDoorOpen(const UObject* WorldContextObject, float OpenAlpha)
{
	return ApplyCampaignOutpostDoor(FindCampaignOutpost(WorldContextObject), OpenAlpha);
}

float ARTSGameMode::GetCampaignOutpostDoorOpen(const UObject* WorldContextObject)
{
	const AActor* Outpost = FindCampaignOutpost(WorldContextObject);
	if (!Outpost)
	{
		return -1.0f;
	}
	const USceneComponent* Slider = Outpost->FindComponentByTag<USceneComponent>(FName(TEXT("P6OutpostDoorSlider")));
	if (!Slider)
	{
		return -1.0f;
	}
	constexpr float ClosedCenterZ = 122.0f;
	constexpr float SlideDistance = 242.0f;
	return FMath::Clamp((ClosedCenterZ - Slider->GetRelativeLocation().Z) / SlideDistance, 0.0f, 1.0f);
}

ARTSGameMode::ARTSGameMode()
{
	DefaultPawnClass = ARTSCameraPawn::StaticClass();
	PlayerControllerClass = ARTSPlayerController::StaticClass();
	bPauseable = true;
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
}

void ARTSGameMode::StartPlay()
{
	Super::StartPlay();
	SpawnBaselineSelectionFixture();
	SpawnCombatScenario();
	const APlayerController* Player = GetWorld()->GetFirstPlayerController();
	if (IsValid(Player) && Player->IsA<ARTSPlayerController>() && IsValid(Player->GetPawn()) && Player->GetPawn()->IsA<ARTSCameraPawn>())
	{
		UE_LOG(LogRTSEntry, Display, TEXT("RTS entry ready: Map=%s Mode=%s Controller=%s Pawn=%s"),
			*GetWorld()->GetMapName(), *GetClass()->GetName(), *Player->GetClass()->GetName(), *Player->GetPawn()->GetClass()->GetName());
	}
	else if (GetNetMode() == NM_Standalone)
	{
		UE_LOG(LogRTSEntry, Warning, TEXT("RTS entry has no RTS controller/pawn: Map=%s Controller=%s Pawn=%s"),
			*GetWorld()->GetMapName(), *GetNameSafe(Player), *GetNameSafe(IsValid(Player) ? Player->GetPawn() : nullptr));
	}
}

void ARTSGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	URTSCombatSimulation* Simulation = CombatSimulation.Get();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return;
	}
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	for (const FRTSCombatEvent& Event : Simulation->GetRecentEvents())
	{
		if (Event.Sequence <= LastPrintedCombatEventSequence)
		{
			continue;
		}
		LastPrintedCombatEventSequence = Event.Sequence;
		if (Event.Type == ERTSCombatEventType::FirePulse || Event.Type == ERTSCombatEventType::DamageApplied
			|| Event.Type == ERTSCombatEventType::TargetAcquired)
		{
			continue;
		}
		const FString Line = FString::Printf(TEXT("[P02-05] t=%.2f Event=%s Source=%s Target=%s Value=%.1f %s"),
			Event.TimeSeconds, EventLabel(Event.Type), *Event.SourceKey.ToString(), *Event.TargetKey.ToString(), Event.Value, *Event.Text);
		UKismetSystemLibrary::PrintString(this, Line, false, true, FLinearColor(1.0f, 0.88f, 0.42f), 3.0f, FName(TEXT("P02CombatEvent")));
	}
	CombatTelemetryTimer += DeltaSeconds;
	const int32 CurrentOutcome = static_cast<int32>(Snapshot.Outcome);
	if (CombatTelemetryTimer >= CombatTelemetryPeriod || CurrentOutcome != LastPrintedOutcome)
	{
		CombatTelemetryTimer = 0.0f;
		LastPrintedOutcome = CurrentOutcome;
		PrintCombatSnapshot(TEXT("Tick"));
	}
}

void ARTSGameMode::PrintCombatEventSummary() const
{
	PrintCombatSnapshot(TEXT("Start"));
}

FRTSCaptureConfig ARTSGameMode::BuildCaptureConfig() const
{
	FRTSCaptureConfig Config = RTSCaptureRules::MakeDefaultConfig();
	Config.Center = CaptureCenter;
	Config.Radius = FMath::Max(0.0f, CaptureRadius);
	Config.TickSeconds = FMath::Max(0.01f, CaptureTickSeconds);
	Config.CaptureTicks = FMath::Max(1, FMath::RoundToInt(CaptureDurationSeconds / Config.TickSeconds));
	Config.ScoreTenthsPerTick = FMath::Max(0, FMath::RoundToInt(CaptureScorePerSecond * Config.TickSeconds * 10.0));
	Config.GoalScoreTenths = FMath::Max(1, FMath::RoundToInt(CaptureGoalScore * 10.0f));
	Config.MatchTicks = FMath::Max(1, FMath::RoundToInt(CaptureMatchSeconds / Config.TickSeconds));
	return Config;
}

FRTSCampaignConfig ARTSGameMode::BuildCampaignConfig() const
{
	FRTSCampaignConfig Config = RTSCaptureRules::MakeDefaultCampaignConfig();
	Config.Relay = BuildCaptureConfig();
	Config.EvacCenter = EvacCenter;
	Config.EvacRadius = FMath::Max(0.0f, EvacRadius);
	Config.TickSeconds = FMath::Max(0.01f, CaptureTickSeconds);
	Config.DefendHoldTicks = FMath::Max(1, FMath::RoundToInt(CampaignDefendSeconds / Config.TickSeconds));
	Config.EvacHoldTicks = FMath::Max(1, FMath::RoundToInt(CampaignEvacSeconds / Config.TickSeconds));
	Config.EvacRequiredUnits = FMath::Max(1, CampaignEvacRequiredUnits);
	Config.MatchTicks = FMath::Max(1, FMath::RoundToInt(CampaignMatchSeconds / Config.TickSeconds));
	return Config;
}

void ARTSGameMode::PrintCombatSnapshot(const TCHAR* Context) const
{
	const URTSCombatSimulation* Simulation = CombatSimulation.Get();
	if (!Simulation)
	{
		return;
	}
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	int32 G1Alive = 0;
	int32 G2Alive = 0;
	int32 G3Alive = 0;
	float MinHealth = 1000.0f;
	float MinEnergy = 1000.0f;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		MinHealth = FMath::Min(MinHealth, Unit.Health);
		MinEnergy = FMath::Min(MinEnergy, Unit.Energy);
		if (Unit.GroupKey == CombatGroupG1) { ++G1Alive; }
		else if (Unit.GroupKey == CombatGroupG2) { ++G2Alive; }
		else if (Unit.GroupKey == CombatGroupG3) { ++G3Alive; }
	}
	if (Snapshot.FriendlyAlive == 0) { MinHealth = 0.0f; }
	const FString Line = FString::Printf(
		TEXT("[P02-05] %s t=%.2f outcome=%s paused=%d buffer=%.2f/%.2f aliveF=%d/%d aliveE=%d/%d G1=%d G2=%d G3=%d shots=%d dmg=%.0f minHP=%.0f minEnergy=%.1f recharge=%d/%d occludedPairs=%d engagements=%d"),
		Context, Snapshot.ElapsedSeconds, OutcomeLabel(Snapshot.Outcome), Snapshot.bPaused ? 1 : 0,
		Snapshot.BufferRemaining, Snapshot.BufferDuration, Snapshot.FriendlyAlive, Snapshot.FriendlyTotal,
		Snapshot.EnemyAlive, Snapshot.EnemyTotal, G1Alive, G2Alive, G3Alive,
		Snapshot.TotalShotsFired, Snapshot.TotalDamageApplied, MinHealth, Snapshot.MinEnergyObserved,
		Snapshot.RechargeStarts, Snapshot.RechargeRecoveries, Snapshot.OccludedEnemyPairs, Snapshot.ActiveEngagements);
	UKismetSystemLibrary::PrintString(this, Line, false, true, FLinearColor(0.45f, 0.95f, 1.0f), 2.5f, FName(TEXT("P02CombatSummary")));
	const FString CaptureLine = FString::Printf(
		TEXT("[RTSCapture] %s mode=%d status=%s owner=%s p=%d(%.1fs) score=%.1f/%.1f goal=%.1f inZone=%d/%d contested=%d scoring=%s clock=%.1f rem=%.1f end=%s reason=%s"),
		Context, Snapshot.bCampaignEnabled ? 2 : (Snapshot.bCaptureEnabled ? 1 : 0), *Snapshot.CaptureStatusText, RTSCaptureRules::OwnerLabel(Snapshot.CaptureOwner),
		Snapshot.CaptureProgressCells, Snapshot.CaptureProgressSeconds, Snapshot.FriendlyScore, Snapshot.EnemyScore, Snapshot.CaptureGoalScore,
		Snapshot.bFriendlyInCaptureZone ? 1 : 0, Snapshot.bEnemyInCaptureZone ? 1 : 0, Snapshot.bCaptureContested ? 1 : 0,
		RTSCaptureRules::OwnerLabel(Snapshot.CaptureScoringSide), Snapshot.MatchTimeElapsed, Snapshot.MatchTimeRemaining,
		RTSCaptureRules::EndReasonLabel(Snapshot.CaptureEndReason), *Snapshot.CaptureReason);
	UKismetSystemLibrary::PrintString(this, CaptureLine, false, true, FLinearColor(0.95f, 0.75f, 0.35f), 3.0f, FName(TEXT("RTSCaptureSummary")));
	if (Snapshot.bCampaignEnabled)
	{
		const FString CampaignLine = FString::Printf(
			TEXT("[RTSCampaign] %s phase=%s briefing=%d confirmed=%d defend=%.1f/%.1f evac=%.1f/%.1f units=%d/%d ready=%d clock=%.1f rem=%.1f end=%s reason=%s"),
			Context, *Snapshot.CampaignPhaseText, Snapshot.bCampaignBriefing ? 1 : 0, Snapshot.bCampaignConfirmed ? 1 : 0,
			Snapshot.CampaignDefendSeconds, Snapshot.CampaignDefendGoalSeconds,
			Snapshot.CampaignEvacSeconds, Snapshot.CampaignEvacGoalSeconds,
			Snapshot.CampaignEvacPresent, Snapshot.CampaignEvacRequired, Snapshot.bCampaignEvacReady ? 1 : 0,
			Snapshot.CampaignMatchSeconds, Snapshot.CampaignMatchRemainingSeconds,
			RTSCaptureRules::EndReasonLabel(Snapshot.CaptureEndReason), *Snapshot.CaptureReason);
		UKismetSystemLibrary::PrintString(this, CampaignLine, false, true, FLinearColor(0.55f, 0.85f, 1.0f), 3.0f, FName(TEXT("RTSCampaignSummary")));
	}
}

void ARTSGameMode::SpawnBaselineSelectionFixture()
{
	UWorld* World = GetWorld();
	if (bBaselineSelectionFixtureSeeded || !World || !World->IsGameWorld())
	{
		return;
	}
	const FString MapPackageName = UWorld::RemovePIEPrefix(World->GetOutermost()->GetName());
	if (MapPackageName != TEXT("/Game/Maps/Test_Baseline") && MapPackageName != TEXT("/Game/Maps/Test_Baseline_NavLab"))
	{
		return;
	}
	bBaselineSelectionFixtureSeeded = true;

	// Fixed staging coordinates, not a dependency on the live camera or player input.
	const FVector Origin(-1800.0, -1500.0, 0.0);
	const FRotator LayoutYaw(0.0, 40.0, 0.0);
	const FVector Forward = LayoutYaw.Vector();
	const FVector Right = FVector::CrossProduct(FVector::UpVector, Forward);
	const FRotator Facing(0.0, 220.0, 0.0);
	const FCollisionQueryParams GroundQuery(SCENE_QUERY_STAT(P0102Ground), true);

	for (int32 Group = 0; Group < FixtureGroupCount; ++Group)
	{
		const FName GroupKey = MakeFixtureGroupKey(Group);
		const FVector Center = Origin + (Group - 1) * 2080.0 * Right;
		for (int32 Member = 0; Member < MembersPerFixtureGroup; ++Member)
		{
			const int32 Row = Member / 3;
			const int32 Column = Member % 3;
			const FVector XY = Center + ((Column - 1) * 540.0 + (Row - 0.5) * 135.0) * Right
				+ (Row - 0.5) * 640.0 * Forward;
			FHitResult Ground;
			if (!World->LineTraceSingleByChannel(Ground, XY + FVector(0, 0, 4000), XY - FVector(0, 0, 4000), ECC_Visibility, GroundQuery))
			{
				UE_LOG(LogRTSEntry, Error, TEXT("P01-02: missing ground for %s slot %d at %s"), *GroupKey.ToString(), Member + 1, *XY.ToCompactString());
				continue;
			}
			const FTransform Pose(Facing, Ground.ImpactPoint + FVector(0, 0, 4));
			ARTSSelectionMember* Actor = World->SpawnActorDeferred<ARTSSelectionMember>(ARTSSelectionMember::StaticClass(), Pose,
				nullptr, nullptr, ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
			const FName MemberKey(*FString::Printf(TEXT("P01_02_Member_%02d_%02d"), Group + 1, Member + 1));
			if (Actor && Actor->InitializeSelectionMember(MemberKey, GroupKey, FixtureColors[Group]))
			{
				Actor->FinishSpawning(Pose);
			}
			else
			{
				if (Actor)
				{
					Actor->Destroy();
				}
				UE_LOG(LogRTSEntry, Error, TEXT("P01-02: could not initialize %s"), *MemberKey.ToString());
			}
		}
	}

	// Inspect the actual world, not just successful spawn attempts. Also probe each query shape.
	TSet<FName> UniqueMembers;
	TMap<FName, int32> GroupCounts;
	int32 EligibleCount = 0;
	int32 VisibilityHits = 0;
	int32 TotalCount = 0;
	for (TActorIterator<ARTSSelectionMember> It(World); It; ++It)
	{
		const ARTSSelectionMember& Actor = **It;
		++TotalCount;
		if (!Actor.IsSelectionEligible())
		{
			continue;
		}
		++EligibleCount;
		UniqueMembers.Add(Actor.GetSelectionMemberKey());
		++GroupCounts.FindOrAdd(Actor.GetSelectionGroupKey());
		const FVector Anchor = Actor.GetSelectionAnchor();
		FHitResult Hit;
		if (World->LineTraceSingleByChannel(Hit, Anchor + FVector(0, 0, 240), Anchor, ECC_Visibility) && Hit.GetActor() == &Actor)
		{
			++VisibilityHits;
		}
	}
	const int32 ExpectedTotal = FixtureGroupCount * MembersPerFixtureGroup;
	const int32 Group0 = GroupCounts.FindRef(MakeFixtureGroupKey(0));
	const int32 Group1 = GroupCounts.FindRef(MakeFixtureGroupKey(1));
	const int32 Group2 = GroupCounts.FindRef(MakeFixtureGroupKey(2));
	const bool bPass = TotalCount == ExpectedTotal && EligibleCount == ExpectedTotal && UniqueMembers.Num() == ExpectedTotal
		&& GroupCounts.Num() == FixtureGroupCount && VisibilityHits == ExpectedTotal
		&& Group0 == MembersPerFixtureGroup && Group1 == MembersPerFixtureGroup && Group2 == MembersPerFixtureGroup;
	const FString Report = FString::Printf(TEXT("P01-02 %s: actors=%d eligible=%d unique=%d groups=%d (%d/%d/%d) visibility=%d"),
		bPass ? TEXT("PASS") : TEXT("FAIL"), TotalCount, EligibleCount, UniqueMembers.Num(), GroupCounts.Num(), Group0, Group1, Group2, VisibilityHits);
	UKismetSystemLibrary::PrintString(World, Report, false, true);
	if (!bPass)
	{
		UE_LOG(LogRTSEntry, Error, TEXT("%s"), *Report);
	}
}

void ARTSGameMode::SpawnCombatScenario()
{
	UWorld* World = GetWorld();
	if (bCombatFixtureSeeded || !World || !World->IsGameWorld()
		|| UWorld::RemovePIEPrefix(World->GetOutermost()->GetName()) != TEXT("/Game/Maps/Test_Combat"))
	{
		return;
	}
	bCombatFixtureSeeded = true;

	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation)
	{
		UKismetSystemLibrary::PrintString(World, TEXT("[P02-05] FAIL: combat simulation subsystem unavailable"), false, true);
		UE_LOG(LogRTSEntry, Error, TEXT("P02-05: combat simulation subsystem unavailable"));
		return;
	}

	struct FCombatGroupSpec
	{
		FName GroupKey;
		const TCHAR* UnitPrefix;
		FVector Center;
		float Yaw;
		ERTSCombatFaction Faction;
		FLinearColor Color;
		float BackOffset;
	};
	const FCombatGroupSpec Groups[] =
	{
		{CombatGroupG1, TEXT("P02_G1"), FVector(-1500.0, -2500.0, 0.0), 114.0f, ERTSCombatFaction::Friendly, FLinearColor(0.04f, 0.43f, 1.0f), 0.0f},
		{CombatGroupG2, TEXT("P02_G2"), FVector(-2300.0, -700.0, 0.0), -66.0f, ERTSCombatFaction::Enemy, FLinearColor(1.0f, 0.10f, 0.06f), 0.0f},
		// G3 sits behind Wall_Main; shift the formation 120 cm away from its facing so every capsule clears the wall.
		{CombatGroupG3, TEXT("P02_G3"), FVector(-900.0, 100.0, 0.0), -150.0f, ERTSCombatFaction::Friendly, FLinearColor(0.03f, 0.88f, 0.95f), 120.0f}
	};

	TArray<FVector> PlacedPositions;
	TArray<ARTSSelectionMember*> SpawnedActors;
	int32 FailedSpawns = 0;
	const FCollisionQueryParams GroundQuery(SCENE_QUERY_STAT(P0205Ground), true);
	const FCollisionQueryParams OverlapQuery(SCENE_QUERY_STAT(P0205SpawnClearance), true);

	for (const FCombatGroupSpec& Spec : Groups)
	{
		const FRotator Facing(0.0f, Spec.Yaw, 0.0f);
		const FVector Forward = Facing.Vector();
		const FVector Right = FVector::CrossProduct(FVector::UpVector, Forward);
		const FVector GroupCenter = Spec.Center - Forward * Spec.BackOffset;
		for (int32 Member = 0; Member < MembersPerFixtureGroup; ++Member)
		{
			const int32 Row = Member / 3;
			const int32 Column = Member % 3;
			const FVector BaseXY = GroupCenter + (Column - 1) * 320.0 * Right + (Row - 0.5) * 300.0 * Forward;
			FVector SpawnLocation = FVector::ZeroVector;
			bool bFoundSlot = false;
			for (int32 Attempt = 0; Attempt < 8 && !bFoundSlot; ++Attempt)
			{
				const FVector XY = BaseXY - Forward * (300.0 * Attempt);
				FHitResult Ground;
				if (!World->LineTraceSingleByObjectType(Ground, XY + FVector(0, 0, 4000), XY - FVector(0, 0, 4000),
					FCollisionObjectQueryParams(ECC_WorldStatic), GroundQuery))
				{
					continue;
				}
				if (Ground.ImpactPoint.Z > 20.0 || Ground.ImpactPoint.Z < -50.0)
				{
					continue;
				}
				const FVector Candidate = Ground.ImpactPoint + FVector(0, 0, 4);
				if (World->OverlapAnyTestByObjectType(Candidate + FVector(0, 0, 180), FQuat::Identity,
					FCollisionObjectQueryParams(ECC_WorldStatic), FCollisionShape::MakeSphere(170.0f), OverlapQuery))
				{
					continue;
				}
				bool bSpacingOk = true;
				for (const FVector& Placed : PlacedPositions)
				{
					if (FVector::Dist2D(Placed, Candidate) < 290.0)
					{
						bSpacingOk = false;
						break;
					}
				}
				if (!bSpacingOk)
				{
					continue;
				}
				SpawnLocation = Candidate;
				bFoundSlot = true;
			}
			const FName MemberKey(*FString::Printf(TEXT("%s_%02d"), Spec.UnitPrefix, Member + 1));
			if (!bFoundSlot)
			{
				++FailedSpawns;
				UE_LOG(LogRTSEntry, Error, TEXT("P02-05: no clear spawn slot for %s"), *MemberKey.ToString());
				continue;
			}
			const FTransform Pose(Facing, SpawnLocation);
			ARTSSelectionMember* Actor = World->SpawnActorDeferred<ARTSSelectionMember>(ARTSSelectionMember::StaticClass(), Pose,
				nullptr, nullptr, ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
			if (Actor && Actor->InitializeCombatMember(MemberKey, Spec.GroupKey, Spec.Color, Spec.Faction))
			{
				Actor->FinishSpawning(Pose);
				SpawnedActors.Add(Actor);
				PlacedPositions.Add(SpawnLocation);
				Simulation->RegisterCombatUnit(*Actor, MemberKey, Spec.GroupKey, Spec.Faction);
			}
			else
			{
				if (Actor)
				{
					Actor->Destroy();
				}
				++FailedSpawns;
				UE_LOG(LogRTSEntry, Error, TEXT("P02-05: could not initialize %s"), *MemberKey.ToString());
			}
		}
	}

	double MinSpacing = TNumericLimits<double>::Max();
	for (int32 A = 0; A < PlacedPositions.Num(); ++A)
	{
		for (int32 B = A + 1; B < PlacedPositions.Num(); ++B)
		{
			MinSpacing = FMath::Min(MinSpacing, FVector::Dist2D(PlacedPositions[A], PlacedPositions[B]));
		}
	}
	int32 EligibleFriendlies = 0;
	int32 Enemies = 0;
	for (const ARTSSelectionMember* Actor : SpawnedActors)
	{
		if (Actor->GetCombatFaction() == ERTSCombatFaction::Enemy)
		{
			++Enemies;
		}
		else if (Actor->IsSelectionEligible())
		{
			++EligibleFriendlies;
		}
	}
	const bool bSpawnPass = FailedSpawns == 0 && SpawnedActors.Num() == 18 && EligibleFriendlies == 12 && Enemies == 6 && MinSpacing >= 290.0;
	const FString SpawnReport = FString::Printf(TEXT("[P02-05] Spawn %s: total=%d friendlySelectable=%d enemy=%d minSpacing=%.1fcm buffer=%.1fs"),
		bSpawnPass ? TEXT("PASS") : TEXT("FAIL"), SpawnedActors.Num(), EligibleFriendlies, Enemies, MinSpacing, CombatEntryBufferSeconds);
	UKismetSystemLibrary::PrintString(World, SpawnReport, false, true, FLinearColor(0.45f, 0.95f, 1.0f), 5.0f, FName(TEXT("P02CombatSpawn")));
	if (!bSpawnPass)
	{
		UE_LOG(LogRTSEntry, Error, TEXT("%s"), *SpawnReport);
	}

	if (CVarRTSP8Combat.GetValueOnGameThread() != 0)
	{
		URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>();
		const FCollisionObjectQueryParams P8WorldStaticQuery(ECC_WorldStatic);
		const FVector2D P8SearchOffsets[] =
		{
			FVector2D(0.0, 0.0), FVector2D(-140.0, 0.0), FVector2D(-280.0, 0.0), FVector2D(140.0, 0.0),
			FVector2D(0.0, 140.0), FVector2D(0.0, -140.0), FVector2D(-140.0, 140.0), FVector2D(-140.0, -140.0),
			FVector2D(280.0, 0.0), FVector2D(0.0, 280.0), FVector2D(0.0, -280.0)
		};
		const auto PointToOrientedHull = [](const FVector& Point, const FVector& HullCenter, float HullYawDeg) -> double
		{
			const FVector2D Local = FVector2D(Point.X - HullCenter.X, Point.Y - HullCenter.Y).GetRotated(-HullYawDeg);
			const double CX = FMath::Clamp(Local.X, -static_cast<double>(ARTSVehicleLabVehicle::HullHalfLength), static_cast<double>(ARTSVehicleLabVehicle::HullHalfLength));
			const double CY = FMath::Clamp(Local.Y, -static_cast<double>(ARTSVehicleLabVehicle::HullHalfWidth), static_cast<double>(ARTSVehicleLabVehicle::HullHalfWidth));
			return FVector2D(Local.X - CX, Local.Y - CY).Size();
		};
		const auto FindP8Slot = [&](const FVector2D& BaseXY, float Yaw, bool bVehicle, FVector& OutLocation) -> bool
		{
			const FQuat YawQuat(FRotator(0.0f, Yaw, 0.0f));
			for (const FVector2D& Offset : P8SearchOffsets)
			{
				const FVector XY(BaseXY.X + Offset.X, BaseXY.Y + Offset.Y, 0.0);
				FHitResult Ground;
				if (!World->LineTraceSingleByObjectType(Ground, XY + FVector(0, 0, 4000), XY - FVector(0, 0, 4000), P8WorldStaticQuery, GroundQuery))
				{
					continue;
				}
				if (Ground.ImpactPoint.Z > 20.0 || Ground.ImpactPoint.Z < -50.0)
				{
					continue;
				}
				const FVector Candidate = Ground.ImpactPoint + FVector(0, 0, 4);
				if (bVehicle)
				{
					if (World->OverlapAnyTestByObjectType(Candidate + FVector(0, 0, 110), YawQuat, P8WorldStaticQuery,
						FCollisionShape::MakeBox(FVector(ARTSVehicleLabVehicle::HullHalfLength + 8.0f, ARTSVehicleLabVehicle::HullHalfWidth + 8.0f, 95.0f)), OverlapQuery))
					{
						continue;
					}
				}
				else if (World->OverlapAnyTestByObjectType(Candidate + FVector(0, 0, 180), FQuat::Identity, P8WorldStaticQuery, FCollisionShape::MakeSphere(170.0f), OverlapQuery))
				{
					continue;
				}
				bool bSpacingOk = true;
				for (const FVector& Placed : PlacedPositions)
				{
					const double Dist = bVehicle ? PointToOrientedHull(Placed, Candidate, Yaw) : FVector::Dist2D(Placed, Candidate);
					if (Dist < 290.0)
					{
						bSpacingOk = false;
						break;
					}
				}
				if (!bSpacingOk)
				{
					continue;
				}
				OutLocation = Candidate;
				return true;
			}
			return false;
		};
		int32 P8SpawnedCount = 0;
		int32 P8FailedCount = 0;
		const auto LogP8Combat = [World](const FString& Line, bool bError)
		{
			UKismetSystemLibrary::PrintString(World, Line, false, true, bError ? FLinearColor(1.0f, 0.25f, 0.2f) : FLinearColor(0.35f, 0.8f, 1.0f), 8.0f, FName(TEXT("P8Combat")));
			UE_LOG(LogRTSEntry, Display, TEXT("%s"), *Line);
			if (bError)
			{
				UE_LOG(LogRTSEntry, Error, TEXT("%s"), *Line);
			}
		};
		const auto SpawnP8Member = [&](FName GroupKey, FName MemberKey, const FVector& Loc, float Yaw, ERTSCombatFaction Faction, const FLinearColor& Color, ERTSCombatMemberRole InRole, const TCHAR* RoleLabel)
		{
			const FTransform Pose(FRotator(0.0f, Yaw, 0.0f), Loc);
			ARTSSelectionMember* Actor = World->SpawnActorDeferred<ARTSSelectionMember>(ARTSSelectionMember::StaticClass(), Pose,
				nullptr, nullptr, ESpawnActorCollisionHandlingMethod::AlwaysSpawn);
			if (Actor && Actor->InitializeCombatMember(MemberKey, GroupKey, Color, Faction, InRole))
			{
				Actor->FinishSpawning(Pose);
				Simulation->RegisterCombatUnit(*Actor, MemberKey, GroupKey, Faction);
				const bool bMoveRegistered = Movement ? Movement->RegisterMember(*Actor) : false;
				PlacedPositions.Add(Loc);
				++P8SpawnedCount;
				LogP8Combat(FString::Printf(TEXT("[P8Combat] Spawn group=%s key=%s role=%s faction=%s loc=(%.0f,%.0f,%.0f) yaw=%.1f combatReg=1 moveReg=%d armored=%d antiArmor=%d hullYaw=%.1f turretYaw=%.1f muzzle=(%.0f,%.0f,%.0f)"),
					*GroupKey.ToString(), *MemberKey.ToString(), RoleLabel, Faction == ERTSCombatFaction::Enemy ? TEXT("Enemy") : TEXT("Friendly"),
					Loc.X, Loc.Y, Loc.Z, Yaw, bMoveRegistered ? 1 : 0, Actor->IsArmoredVehicle() ? 1 : 0, Actor->IsAntiArmorInfantry() ? 1 : 0,
					Actor->GetHullYawWorld(), Actor->GetTurretYawWorld(), Actor->GetMuzzleWorldLocation().X, Actor->GetMuzzleWorldLocation().Y, Actor->GetMuzzleWorldLocation().Z), false);
			}
			else
			{
				if (Actor)
				{
					Actor->Destroy();
				}
				++P8FailedCount;
				LogP8Combat(FString::Printf(TEXT("[P8Combat] Spawn FAIL group=%s key=%s role=%s loc=(%.0f,%.0f,%.0f)"),
					*GroupKey.ToString(), *MemberKey.ToString(), RoleLabel, Loc.X, Loc.Y, Loc.Z), true);
			}
		};

		// G5: 3 friendly blue anti-armor infantry, 320 cm lateral spacing, facing G7; inside the default camera view.
		const float G5Yaw = -71.6f;
		const FVector2D G5Center(-250.0, 850.0);
		const FVector G5Forward = FRotator(0.0f, G5Yaw, 0.0f).Vector();
		const FVector G5Right = FVector::CrossProduct(FVector::UpVector, G5Forward);
		for (int32 Member = 0; Member < 3; ++Member)
		{
			const FVector2D BaseXY = G5Center + (Member - 1) * 320.0 * FVector2D(G5Right.X, G5Right.Y);
			const FName MemberKey(*FString::Printf(TEXT("P02_G5_%02d"), Member + 1));
			FVector Loc = FVector::ZeroVector;
			if (!FindP8Slot(BaseXY, G5Yaw, false, Loc))
			{
				++P8FailedCount;
				LogP8Combat(FString::Printf(TEXT("[P8Combat] Spawn FAIL group=%s key=%s role=AntiArmorInfantry base=(%.0f,%.0f) no clear slot"), *CombatGroupG5.ToString(), *MemberKey.ToString(), BaseXY.X, BaseXY.Y), true);
				continue;
			}
			SpawnP8Member(CombatGroupG5, MemberKey, Loc, G5Yaw, ERTSCombatFaction::Friendly, P8FriendlyBlue, ERTSCombatMemberRole::AntiArmorInfantry, TEXT("AntiArmorInfantry"));
		}

		// G6: friendly armored car on the open east apron, hull facing G7; visible in the default camera view.
		FVector G6Loc = FVector::ZeroVector;
		if (FindP8Slot(FVector2D(570.0, -1600.0), 108.5f, true, G6Loc))
		{
			SpawnP8Member(CombatGroupG6, FName(TEXT("P02_G6_01")), G6Loc, 108.5f, ERTSCombatFaction::Friendly, P8VehicleFriendlyBlue, ERTSCombatMemberRole::ArmoredVehicle, TEXT("ArmoredVehicle"));
		}
		else
		{
			++P8FailedCount;
			LogP8Combat(FString::Printf(TEXT("[P8Combat] Spawn FAIL group=%s key=P02_G6_01 role=ArmoredVehicle no clear slot"), *CombatGroupG6.ToString()), true);
		}

		// G7: single enemy armored car on the open east ground, facing G6, far enough not to be instantly destroyed at round start.
		FVector G7Loc = FVector::ZeroVector;
		if (FindP8Slot(FVector2D(0.0, 100.0), -71.5f, true, G7Loc))
		{
			SpawnP8Member(CombatGroupG7, FName(TEXT("P02_G7_01")), G7Loc, -71.5f, ERTSCombatFaction::Enemy, P8VehicleEnemyRed, ERTSCombatMemberRole::ArmoredVehicle, TEXT("ArmoredVehicle"));
		}
		else
		{
			++P8FailedCount;
			LogP8Combat(FString::Printf(TEXT("[P8Combat] Spawn FAIL group=%s key=P02_G7_01 role=ArmoredVehicle no clear slot"), *CombatGroupG7.ToString()), true);
		}

		int32 TotalCombatUnits = 0;
		int32 FriendlyCombatUnits = 0;
		int32 EnemyCombatUnits = 0;
		int32 G5Count = 0;
		int32 G6Count = 0;
		int32 G7Count = 0;
		for (TActorIterator<ARTSSelectionMember> It(World); It; ++It)
		{
			const ARTSSelectionMember& Actor = **It;
			if (!Actor.IsCombatMember() || !Actor.IsCombatAlive())
			{
				continue;
			}
			++TotalCombatUnits;
			if (Actor.GetCombatFaction() == ERTSCombatFaction::Enemy) { ++EnemyCombatUnits; } else { ++FriendlyCombatUnits; }
			if (Actor.GetSelectionGroupKey() == CombatGroupG5) { ++G5Count; }
			else if (Actor.GetSelectionGroupKey() == CombatGroupG6) { ++G6Count; }
			else if (Actor.GetSelectionGroupKey() == CombatGroupG7) { ++G7Count; }
		}
		const FRTSCombatSnapshot PreStartSnapshot = Simulation->GetSnapshot();
		const bool bP8SpawnPass = P8FailedCount == 0 && P8SpawnedCount == 5 && TotalCombatUnits == 23 && FriendlyCombatUnits == 16 && EnemyCombatUnits == 7
			&& G5Count == 3 && G6Count == 1 && G7Count == 1 && PreStartSnapshot.Units.Num() == 23;
		const FString P8Report = FString::Printf(TEXT("[P8Combat] Spawn %s: added=%d/5 total=%d friendly=%d enemy=%d G5=%d G6=%d G7=%d registered=%d G6=(%.0f,%.0f) G7=(%.0f,%.0f)"),
			bP8SpawnPass ? TEXT("PASS") : TEXT("FAIL"), P8SpawnedCount, TotalCombatUnits, FriendlyCombatUnits, EnemyCombatUnits, G5Count, G6Count, G7Count, PreStartSnapshot.Units.Num(),
			G6Loc.X, G6Loc.Y, G7Loc.X, G7Loc.Y);
		LogP8Combat(P8Report, !bP8SpawnPass);

		// P9: red standard infantry squads G8 (west) and G9 (north), Test_Combat campaign mode (RTS.Capture=2) only.
		const IConsoleVariable* CaptureModeCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("RTS.Capture"));
		const int32 RequestedCaptureMode = CaptureModeCVar ? CaptureModeCVar->GetInt() : 2;
		if (CVarRTSP9Squads.GetValueOnGameThread() != 0 && RequestedCaptureMode == 2)
		{
			int32 P9SpawnedCount = 0;
			int32 P9FailedCount = 0;
			TArray<FVector> P9Positions;
			const auto LogP9Squads = [World](const FString& Line, bool bError)
			{
				UKismetSystemLibrary::PrintString(World, Line, false, true, bError ? FLinearColor(1.0f, 0.25f, 0.2f) : FLinearColor(1.0f, 0.6f, 0.35f), 8.0f, FName(TEXT("P9Squads")));
				UE_LOG(LogRTSEntry, Display, TEXT("%s"), *Line);
				if (bError)
				{
					UE_LOG(LogRTSEntry, Error, TEXT("%s"), *Line);
				}
			};
			const auto SpawnP9Squad = [&](FName GroupKey, const TCHAR* UnitPrefix, const FVector2D& CenterXY)
			{
				const float Yaw = static_cast<float>(FMath::RadiansToDegrees(FMath::Atan2(-CenterXY.Y, -CenterXY.X)));
				const FVector Forward = FRotator(0.0f, Yaw, 0.0f).Vector();
				const FVector Right = FVector::CrossProduct(FVector::UpVector, Forward);
				for (int32 Member = 0; Member < 3; ++Member)
				{
					const FVector2D BaseXY = CenterXY + (Member - 1) * 390.0 * FVector2D(Right.X, Right.Y);
					const FName MemberKey(*FString::Printf(TEXT("%s_%02d"), UnitPrefix, Member + 1));
					FVector Loc = FVector::ZeroVector;
					if (!FindP8Slot(BaseXY, Yaw, false, Loc))
					{
						++P9FailedCount;
						LogP9Squads(FString::Printf(TEXT("[P9Squads] Spawn FAIL group=%s key=%s role=Infantry base=(%.0f,%.0f) no clear slot"), *GroupKey.ToString(), *MemberKey.ToString(), BaseXY.X, BaseXY.Y), true);
						continue;
					}
					const int32 BeforeSpawned = P8SpawnedCount;
					const int32 BeforeFailed = P8FailedCount;
					SpawnP8Member(GroupKey, MemberKey, Loc, Yaw, ERTSCombatFaction::Enemy, P9EnemyRed, ERTSCombatMemberRole::Infantry, TEXT("Infantry"));
					if (P8SpawnedCount > BeforeSpawned && P8FailedCount == BeforeFailed)
					{
						++P9SpawnedCount;
						P9Positions.Add(Loc);
					}
					else
					{
						++P9FailedCount;
					}
				}
			};
			SpawnP9Squad(CombatGroupG8, TEXT("P02_G8"), FVector2D(-5600.0, -1300.0));
			SpawnP9Squad(CombatGroupG9, TEXT("P02_G9"), FVector2D(-1400.0, 4600.0));
			double P9MinSpacing = TNumericLimits<double>::Max();
			for (int32 A = 0; A < P9Positions.Num(); ++A)
			{
				for (int32 B = A + 1; B < P9Positions.Num(); ++B)
				{
					P9MinSpacing = FMath::Min(P9MinSpacing, FVector::Dist2D(P9Positions[A], P9Positions[B]));
				}
			}
			int32 P9TotalUnits = 0;
			int32 P9FriendlyUnits = 0;
			int32 P9EnemyUnits = 0;
			int32 P9G8Count = 0;
			int32 P9G9Count = 0;
			for (TActorIterator<ARTSSelectionMember> It(World); It; ++It)
			{
				const ARTSSelectionMember& Actor = **It;
				if (!Actor.IsCombatMember() || !Actor.IsCombatAlive())
				{
					continue;
				}
				++P9TotalUnits;
				if (Actor.GetCombatFaction() == ERTSCombatFaction::Enemy) { ++P9EnemyUnits; } else { ++P9FriendlyUnits; }
				if (Actor.GetSelectionGroupKey() == CombatGroupG8) { ++P9G8Count; }
				else if (Actor.GetSelectionGroupKey() == CombatGroupG9) { ++P9G9Count; }
			}
			const FRTSCombatSnapshot P9Snapshot = Simulation->GetSnapshot();
			const bool bP9Pass = P9FailedCount == 0 && P9SpawnedCount == 6 && P9TotalUnits == 29 && P9FriendlyUnits == 16 && P9EnemyUnits == 13
				&& P9G8Count == 3 && P9G9Count == 3 && P9Snapshot.Units.Num() == 29 && P9MinSpacing >= 290.0;
			LogP9Squads(FString::Printf(TEXT("[P9Squads] Spawn %s: added=%d/6 total=%d friendly=%d enemy=%d G8=%d G9=%d registered=%d minSpacing=%.1fcm"),
				bP9Pass ? TEXT("PASS") : TEXT("FAIL"), P9SpawnedCount, P9TotalUnits, P9FriendlyUnits, P9EnemyUnits, P9G8Count, P9G9Count, P9Snapshot.Units.Num(), P9Positions.Num() > 1 ? P9MinSpacing : 0.0), !bP9Pass);
		}
	}

	CombatSimulation = Simulation;
	LastPrintedCombatEventSequence = 0;
	CombatTelemetryTimer = 0.0f;
	LastPrintedOutcome = 0;
	Simulation->SetCaptureConfig(BuildCaptureConfig());
	Simulation->SetCampaignConfig(BuildCampaignConfig());
	Simulation->StartCombat(CombatEntryBufferSeconds);
	if (Simulation->IsScenarioStarted() && Simulation->IsCampaignModeEnabled())
	{
		const FRTSGarrisonSnapshot Garrison = Simulation->GetGarrisonSnapshot();
		if (Garrison.bEnabled && Garrison.SlotLocations.Num() > 0)
		{
			SpawnCampaignOutpostDecor(World, Garrison);
		}
	}
}
