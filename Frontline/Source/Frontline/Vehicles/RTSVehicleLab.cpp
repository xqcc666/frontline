// Copyright Epic Games, Inc. All Rights Reserved.

#include "RTSVehicleLab.h"

#include "Camera/CameraActor.h"
#include "Camera/CameraComponent.h"
#include "CanvasItem.h"
#include "Components/InputComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/Canvas.h"
#include "Engine/Font.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "InputCoreTypes.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Math/RotationMatrix.h"
#include "../Movement/RTSFormationPlanner.h"
#include "../Squads/RTSSquadMovementSubsystem.h"

namespace
{
	const FVector VehicleSpawnLocation(0.0, 0.0, 1.0);
	const FName ColorParam(TEXT("Color"));
	const FName P8LabTag(TEXT("P8Lab"));
	const float SquadGroundZ = 1.0f;
	// Shared planner ground projection on Test_Vehicles floor (top z=0) adds +4 to feet.
	const float SquadFeetZ = 4.0f;
	const float SquadPathWaypointRadius = 20.0f;
	const float SquadPathReplanInterval = 0.4f;
	const float SquadPathReplanStallSeconds = 1.5f;
	const float SquadPathMaxStallSeconds = 4.0f;
	const float SquadOrcaGoalBypassRadius = 72.0f;

	// Shared planner query: 36cm infantry, tangent start (MoveMargin 0), rotated hull rect 196x147,
	// and arena bounds enforced through the dynamic callback.
	FRTSFormationQuery MakeSquadPlannerQuery(const FVector2D& HullPos, float HullYawDeg)
	{
		FRTSFormationQuery Query;
		Query.Radius = ARTSVehicleLabGameMode::InfantryRadius;
		Query.MoveMargin = 0.0;
		Query.PathMargin = 10.0;
		Query.CellSafety = 10.0;
		Query.MaxStep = 32.0;
		Query.Clearance = 36.0;
		Query.HalfHeight = 140.0;
		Query.bUseObstacleRect = true;
		Query.ObstacleCenter = FVector(HullPos.X, HullPos.Y, 0.0);
		Query.ObstacleYawDegrees = HullYawDeg;
		Query.ObstacleHalfLength = ARTSVehicleLabVehicle::HullHalfLength;
		Query.ObstacleHalfWidth = ARTSVehicleLabVehicle::HullHalfWidth;
		const float WorldLimit = ARTSVehicleLabVehicle::BoundsHalfExtent - 170.0f;
		Query.DynamicObstacleTest = [WorldLimit](const FVector& From, const FVector& To, double ActualRadius)
		{
			(void)ActualRadius;
			return FMath::Abs(From.X) > WorldLimit || FMath::Abs(From.Y) > WorldLimit
				|| FMath::Abs(To.X) > WorldLimit || FMath::Abs(To.Y) > WorldLimit;
		};
		return Query;
	}

	// Squad test slots in vehicle local space (X forward, Y right): front, right side, rear.
	const FVector2D SquadFrontSlots[3] = { FVector2D(440.0f, -120.0f), FVector2D(470.0f, 0.0f), FVector2D(440.0f, 120.0f) };
	const FVector2D SquadSideSlots[3] = { FVector2D(120.0f, 440.0f), FVector2D(0.0f, 470.0f), FVector2D(-120.0f, 440.0f) };
	const FVector2D SquadRearSlots[3] = { FVector2D(-440.0f, -120.0f), FVector2D(-470.0f, 0.0f), FVector2D(-440.0f, 120.0f) };

	// Runtime UFont backed by FCoreStyle default composite font (Roboto + DroidSansFallback CJK glyphs).
	// Avoids linking SlateCore symbols directly from this module.
	UFont* GetLabFont(int32 PixelSize)
	{
		static TMap<int32, UFont*> CachedFonts;
		if (UFont** Found = CachedFonts.Find(PixelSize))
		{
			return *Found;
		}
		UFont* Font = NewObject<UFont>(GetTransientPackage(), NAME_None, RF_Transient);
		if (Font)
		{
			Font->FontCacheType = EFontCacheType::Runtime;
			Font->RuntimeFontSource = ERuntimeFontSource::CoreStyleDefault;
			Font->LegacyFontSize = PixelSize;
			Font->LegacyFontName = NAME_None;
			Font->AddToRoot();
			CachedFonts.Add(PixelSize, Font);
		}
		return Font;
	}
}

// =====================================================================================
// FRTSVehicleVisualBuilder (shared P8 armored-car visual recipe)
// =====================================================================================

FRTSVehicleVisualStyle FRTSVehicleVisualBuilder::MakeLabStyle()
{
	return FRTSVehicleVisualStyle();
}

FRTSVehicleVisualStyle FRTSVehicleVisualBuilder::MakeFriendlyCombatStyle()
{
	FRTSVehicleVisualStyle Style;
	Style.Hull = FLinearColor(0.03f, 0.18f, 0.72f);
	Style.HullUpper = FLinearColor(0.07f, 0.36f, 0.95f);
	Style.Track = FLinearColor(0.02f, 0.025f, 0.05f);
	Style.Wheel = FLinearColor(0.58f, 0.72f, 0.92f);
	Style.Turret = FLinearColor(0.08f, 0.48f, 1.0f);
	Style.Mantlet = FLinearColor(0.05f, 0.30f, 0.80f);
	Style.Barrel = FLinearColor(0.45f, 0.80f, 1.0f);
	Style.Dark = FLinearColor(0.04f, 0.06f, 0.12f);
	return Style;
}

FRTSVehicleVisualStyle FRTSVehicleVisualBuilder::MakeEnemyCombatStyle()
{
	FRTSVehicleVisualStyle Style;
	Style.Hull = FLinearColor(0.48f, 0.03f, 0.025f);
	Style.HullUpper = FLinearColor(0.78f, 0.07f, 0.045f);
	Style.Track = FLinearColor(0.035f, 0.02f, 0.02f);
	Style.Wheel = FLinearColor(0.78f, 0.45f, 0.38f);
	Style.Turret = FLinearColor(1.0f, 0.16f, 0.05f);
	Style.Mantlet = FLinearColor(0.72f, 0.08f, 0.03f);
	Style.Barrel = FLinearColor(1.0f, 0.55f, 0.16f);
	Style.Dark = FLinearColor(0.10f, 0.04f, 0.035f);
	return Style;
}

bool FRTSVehicleVisualBuilder::Build(AActor* Owner, USceneComponent* SceneRoot, const FRTSVehicleVisualStyle& Style, bool bCreateMarkers, FRTSVehicleVisualParts& OutParts)
{
	OutParts = FRTSVehicleVisualParts();
	if (!Owner || !SceneRoot)
	{
		return false;
	}
	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UStaticMesh* CylinderMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	UStaticMesh* SphereMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	UMaterialInterface* BaseShape = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	if (!CubeMesh || !CylinderMesh || !SphereMesh || !BaseShape)
	{
		return false;
	}
	const auto MakeMaterial = [Owner, BaseShape, &OutParts](const FLinearColor& Color) -> UMaterialInstanceDynamic*
	{
		UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(BaseShape, Owner);
		if (Material)
		{
			Material->SetVectorParameterValue(ColorParam, Color);
			OutParts.Materials.Add(Material);
		}
		return Material;
	};
	// P10: compact T-series silhouettes within the existing movement envelope.
	// Linear paint values. Keep identification panels separate from the camouflage.
	const bool bOchre = Style.Hull.R > Style.Hull.B && Style.Hull.R > Style.Hull.G;
	const FLinearColor Paint = bOchre ? FLinearColor(.176f,.113f,.060f) : FLinearColor(.063f,.082f,.043f);
	UMaterialInstanceDynamic* MatHull = MakeMaterial(Paint * .72f);
	UMaterialInstanceDynamic* MatHullUpper = MakeMaterial(Paint);
	UMaterialInstanceDynamic* MatTrack = MakeMaterial(FLinearColor(.041f,.037f,.030f));
	UMaterialInstanceDynamic* MatWheel = MakeMaterial(Paint * .89f);
	UMaterialInstanceDynamic* MatTurret = MakeMaterial(Paint * 1.12f);
	UMaterialInstanceDynamic* MatMantlet = MakeMaterial(bOchre ? FLinearColor(.069f,.046f,.031f) : FLinearColor(.028f,.041f,.027f));
	UMaterialInstanceDynamic* MatBarrel = MakeMaterial(FLinearColor(.085f,.083f,.069f));
	UMaterialInstanceDynamic* MatDark = MakeMaterial(FLinearColor(.009f,.011f,.010f));
	UMaterialInstanceDynamic* Marking = MakeMaterial(bOchre ? FLinearColor(.55f,.043f,.012f) : FLinearColor(.015f,.26f,.58f));
	UMaterialInstanceDynamic* Stencil = MakeMaterial(FLinearColor(.56f,.52f,.393f));
	UMaterialInstanceDynamic* Optic = MakeMaterial(FLinearColor(.014f,.088f,.099f));
	UMaterialInstanceDynamic* MatMove = MakeMaterial(Style.MoveMarker);
	UMaterialInstanceDynamic* MatAim = MakeMaterial(Style.AimMarker);
	if (!MatHull || !MatHullUpper || !MatTrack || !MatWheel || !MatTurret || !MatMantlet || !MatBarrel || !MatDark || !MatMove || !MatAim)
	{
		return false;
	}
	const auto AddPart = [Owner, &OutParts](USceneComponent* Parent, UStaticMesh* Mesh, UMaterialInstanceDynamic* Material,
		const FVector& Location, const FRotator& Rotation, const FVector& Scale, const TCHAR* NamePrefix, bool bCastShadow) -> UStaticMeshComponent*
	{
		if (!Parent || !Mesh)
		{
			return nullptr;
		}
		UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(Owner, FName(NamePrefix), RF_Transient);
		if (!Component)
		{
			return nullptr;
		}
		Component->SetMobility(EComponentMobility::Movable);
		Component->SetupAttachment(Parent);
		Component->SetStaticMesh(Mesh);
		if (Material)
		{
			Component->SetMaterial(0, Material);
		}
		Component->SetRelativeLocationAndRotation(Location, Rotation);
		Component->SetRelativeScale3D(Scale);
		Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component->SetGenerateOverlapEvents(false);
		Component->SetCanEverAffectNavigation(false);
		Component->SetCastShadow(bCastShadow);
		Owner->AddInstanceComponent(Component);
		Component->RegisterComponent();
		OutParts.Parts.Add(Component);
		OutParts.PartCount++;
		return Component;
	};

	if (!Marking || !Stencil || !Optic) return false;
	// Mesh, material and moving frame form one draw batch. All distances below are cm.
	struct FDetailBatch
	{
		UStaticMesh* Shape;
		UMaterialInstanceDynamic* Finish;
		TArray<FTransform> Transforms;
	};
	TArray<FDetailBatch> Batches;
	int32 Details = 0;
	const auto Piece = [&](UStaticMesh* Shape, UMaterialInstanceDynamic* Finish, FVector P, FVector Size, FRotator R)
	{
		FDetailBatch* Batch = Batches.FindByPredicate([&](const FDetailBatch& B){ return B.Shape == Shape && B.Finish == Finish; });
		if (!Batch) Batch = &Batches.Add_GetRef(FDetailBatch{Shape,Finish,{}});
		Batch->Transforms.Emplace(R.Quaternion(), P, Size * .01);
	};
	const auto Plate = [&](UMaterialInstanceDynamic* M, FVector P, FVector Size, FRotator R = FRotator::ZeroRotator)
	{
		Piece(CubeMesh,M,P,Size,R);
	};
	const auto Disc = [&](UMaterialInstanceDynamic* M, FVector P, double D, double Length, FRotator R = FRotator::ZeroRotator)
	{
		Piece(CylinderMesh,M,P,FVector(D,D,Length),R);
	};
	const auto Beam = [&](UMaterialInstanceDynamic* M, FVector A, FVector B, double W, double H)
	{
		Plate(M,(A+B)*.5,FVector((B-A).Size(),W,H),(B-A).Rotation());
	};
	const auto Assemble = [&](USceneComponent* Parent, const TCHAR* Frame)
	{
		for (const FDetailBatch& B : Batches)
		{
			const FString Id = FString::Printf(TEXT("P10_%s_%02d"),Frame,OutParts.PartCount);
			UInstancedStaticMeshComponent* C = NewObject<UInstancedStaticMeshComponent>(Owner,FName(*Id),RF_Transient);
			C->SetMobility(EComponentMobility::Movable);
			C->SetupAttachment(Parent);
			C->SetStaticMesh(B.Shape);
			C->SetMaterial(0,B.Finish);
			C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			C->SetGenerateOverlapEvents(false);
			C->SetCanEverAffectNavigation(false);
			Owner->AddInstanceComponent(C);
			C->AddInstances(B.Transforms,false,false,false);
			C->RegisterComponent();
			Details += C->GetInstanceCount();
			OutParts.Parts.Add(C);
			++OutParts.PartCount;
		}
		Batches.Reset();
	};
	const FRotator Axle(0,0,90), Along(90,0,0);
	const bool bT55 = bOchre; // Captured vehicle in the fictional campaign.
	UStaticMesh* Dome = LoadObject<UStaticMesh>(nullptr,TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	if (!Dome) return false;
	const double Wheels55[]={-116,-62,-8,46,114};
	const double Wheels62[]={-116,-53,8,61,114};
	// Sloped glacis with inset core.
	Plate(MatHull,{-7,0,72},{322,171,77});
	Plate(MatHullUpper,{-39,0,112},{278,194,49});
	Plate(MatHullUpper,{-36,0,140},{276,182,12});
	Plate(MatMantlet,{-177,0,97},{12,188,86},FRotator(-8,0,0));
	Beam(MatHull,{144,0,39},{187,0,85},175,14);
	Beam(MatHullUpper,{93,0,140},{188,0,83},188,13);
	Beam(MatHull,{82,0,110},{164,0,61},182,44);
	Beam(MatMantlet,{135,0,122},{147,0,115},155,4);
	for (double S : {-1.,1.})
	{
		const double Y=S*46;
		if (!bT55 || S<0)
		{
			Disc(MatHullUpper,{-163,Y,162},40,79,Axle);
			for (double Offset : {-35.,-21.,21.,35.}) Disc(MatMantlet,{-163,Y+Offset,162},41,2,Axle);
			Disc(MatWheel,{-163,S*86,162},36,2,Axle);
			Disc(MatBarrel,{-156,S*87,170},5,2,Axle);
		}
	}
	// Five paired road wheels, idler, drive sprocket and a closed run of individual shoes.
	for (double S : {-1.,1.})
	{
		const double Y=S*111;
		Plate(MatDark,{0,S*91,66},{322,16,62});
		for (int32 I=-3; I<=3; ++I)
		{
			const bool bEnd=FMath::Abs(I)==3;
			const double X=bEnd?I*54.:(bT55?Wheels55[I+2]:Wheels62[I+2]), Z=bEnd?61.:32., D=bEnd?48.:52.;
			Disc(MatDark,{X,Y,Z},D,34,Axle);
			Disc(MatWheel,{X,S*128,Z},D-8,5,Axle);
			Disc(MatMantlet,{X,S*131,Z},D-15,2,Axle);
			Disc(MatWheel,{X,S*132,Z},D-22,3,Axle);
			Disc(MatBarrel,{X,S*135,Z},13,5,Axle);
			for (int32 J=0; J<8; ++J)
			{
				const double A=J*PI/4., R=bEnd?15.:10.;
				Disc(bEnd?MatDark:MatBarrel,{X+R*FMath::Cos(A),S*134,Z+R*FMath::Sin(A)},bEnd?5.:2.3,2,Axle);
			}
		}
		const FVector Belt[]={{-115,Y,2},{115,Y,2},{176,Y,36},{189,Y,52},{189,Y,70},{179,Y,83},{164,Y,90},{-164,Y,90},{-179,Y,83},{-189,Y,70},{-189,Y,52},{-176,Y,36},{-115,Y,2}};
		for (int32 I=0; I<12; ++I)
		{
			const FVector A=Belt[I], V=Belt[I+1]-A;
			const int32 N=FMath::Max(1,FMath::RoundToInt(V.Size()/12.));
			const FVector Outside=FVector(V.Z,0,-V.X).GetSafeNormal();
			for (int32 J=0; J<N; ++J)
			{
				const FVector P=A+V*((J+.5)/N);
				Plate(MatTrack,P,{V.Size()/N-.35,44,5},V.Rotation());
				Plate(MatDark,P+Outside*3.,{V.Size()/N*.71,31,2},V.Rotation());
				Disc(MatBarrel,{P.X,S*133,P.Z},3.4,3,Axle);
			}
		}
		Plate(MatHullUpper,{0,S*112,99},{375,51,6});
		Plate(MatMantlet,{0,S*136,94},{377,4,10});
		for (int32 I=0; I<4; ++I)
		{
			const double X=-145+I*77.;
			Plate(I==1?MatMantlet:MatHullUpper,{X,S*114,118},{74,40,32});
			Plate(I==1?MatHull:MatTurret,{X,S*114,135},{75,41,3});
			for (double L : {-23.,23.})
			{
				Plate(MatBarrel,{X+L,S*135,129},{5,3,10});
				Plate(MatDark,{X+L,S*114,137},{3,38,1});
			}
		}
		// Front light clusters, headlight guards and mud flaps.
		Plate(MatHull,{152,Y,110},{40,35,18});
		Disc(MatDark,{174,Y,114},17,13,Along);
		Disc(Stencil,{181,Y,114},12,1.5,Along);
		for (double L : {-11.,11.}) Plate(MatBarrel,{177,Y+L,115},{14,2,23});
		Plate(MatBarrel,{177,Y,127},{14,24,2});
		Plate(MatDark,{-189,Y,75},{4,45,48},FRotator(-6,0,0));
		Plate(MatBarrel,{-184,S*65,105},{8,18,14});
		Plate(Marking,{-189,S*65,105},{3,14,8});
		// Engine covers, vents, access catches and two front tow eyes.
		Plate(MatDark,{-137,S*44,147},{63,76,3});
		for (int32 J=0; J<12; ++J) Plate(MatHull,{-164+J*5.,S*44,150},{2.8,73,5},FRotator(22,0,0));
		Plate(MatBarrel,{186,S*65,79},{17,7,12});
		Plate(MatDark,{192,S*65,79},{6,7.5,6});
		Plate(MatMantlet,{68,S*87,145},{59,8,5});
	}
	Disc(MatMantlet,{10,0,148},144,7);
	Disc(MatBarrel,{10,0,152},133,4);
	Plate(MatHull,{96,-49,146},{37,51,6},FRotator(-8,0,0));
	Plate(MatDark,{109,-49,148},{10,36,9});
	Plate(Optic,{114.5,-49,149},{1.5,29,5});
	for (int32 I=0; I<6; ++I) Plate(MatMantlet,{114+I*5.,43,136-I*3.},{3,57,4},FRotator(-31,0,0));
	Assemble(SceneRoot,TEXT("Hull"));

	// Turret root, mantlet, hatch and independently aimed barrel.
	OutParts.TurretRoot = NewObject<USceneComponent>(Owner, TEXT("TurretRoot"), RF_Transient);
	if (OutParts.TurretRoot)
	{
		OutParts.TurretRoot->SetMobility(EComponentMobility::Movable);
		Owner->AddInstanceComponent(OutParts.TurretRoot);
		OutParts.TurretRoot->SetupAttachment(SceneRoot);
		OutParts.TurretRoot->RegisterComponent();
		OutParts.TurretRoot->SetRelativeLocation(FVector(10.0, 0.0, 154.0));
		Disc(MatHull,{0,0,5},146,11);
		const double Radius=bT55?78.:86.;
		Piece(Dome,MatTurret,{-5,0,19},{bT55?170.:188.,Radius*2,85},FRotator::ZeroRotator);
		Disc(MatHullUpper,{-8,0,54},94,4);
		// Offset IR searchlight, guard and recessed glass.
		const double LampY=bT55?37.:43.;
		Plate(MatHull,{57,LampY,37},{19,9,27});
		Disc(MatHullUpper,{66,LampY,49},30,20,Along);
		Disc(MatDark,{76,LampY,49},27,2,Along);
		Disc(Optic,{77,LampY,49},22,1,Along);
		Plate(MatMantlet,{69,LampY,64},{22,23,2});
		for (double S : {-1.,1.})
		{
			const double Rail=S*(Radius+3);
			for (double X : {-39.,-9.,21.}) Disc(MatMantlet,{X,Rail-S*7,23},2,17,Axle);
			Disc(MatMantlet,{-9,Rail,23},2.3,64,Along);
			Plate(MatHull,{-10,Rail,26},{36,2,19});
			Plate(Marking,{-10,Rail+S*1.2,26},{33,1,15});
			for (double X : {-16.,-6.}) Plate(Stencil,{X,Rail+S*2,26},{4,1,15},FRotator(bT55?22.:0.,0,0));
			// Twin roof hatches and forward periscopes.
			Disc(MatDark,{-22,S*28,52},47,3);
			Disc(MatTurret,{-22,S*28,54.5},43,4);
			Plate(MatBarrel,{-43,S*28,56},{5,23,5});
			for (double L : {-7.,7.}) Plate(MatBarrel,{-17,S*28+L,59},{2,2,6});
			Plate(MatBarrel,{-17,S*28,62},{2,16,2});
			Plate(MatMantlet,{12,S*28,56},{17,27,12});
			Plate(Optic,{21,S*28,57},{2,21,6});
			Plate(MatHullUpper,{12,S*28,63},{21,30,2});
			if (S<0)
			{
				Disc(MatHull,{-22,-28,60},40,10);
				Disc(MatTurret,{-22,-28,66},42,4);
				Disc(MatHull,{-53,-43,46},9,15);
				Disc(MatDark,{-53,-43,98},1.1,94);
			}
			else if (!bT55)
			{
				Disc(MatHull,{-28,35,67},7,22);
				Plate(MatTrack,{-16,35,80},{38,8,10});
				Plate(MatWheel,{-17,24,79},{19,15,15});
				Disc(MatDark,{26,35,81},3,50,Along);
				Disc(MatBarrel,{50,35,81},5,6,Along);
			}
		}
		// Roof recognition stripe, rolled tarp and webbing straps on the bustle.
		const double Rack=bT55?-89.:-96.;
		Plate(MatHull,{Rack,0,22},{27,108,5});
		Disc(bT55?MatWheel:MatMantlet,{Rack,0,36},24,102,Axle);
		for (double Y : {-38.,0.,38.}) Disc(MatTrack,{Rack,Y,36},25,4,Axle);
		if (!bT55) Plate(MatMantlet,{-80,0,43},{17,38,14},FRotator(28,0,0));
		else Disc(Marking,{Rack,0,36},25,19,Axle);
		Assemble(OutParts.TurretRoot,TEXT("Turret"));
	}
	OutParts.BarrelPivot = NewObject<USceneComponent>(Owner, TEXT("BarrelPivot"), RF_Transient);
	if (OutParts.BarrelPivot && OutParts.TurretRoot)
	{
		OutParts.BarrelPivot->SetMobility(EComponentMobility::Movable);
		Owner->AddInstanceComponent(OutParts.BarrelPivot);
		OutParts.BarrelPivot->SetupAttachment(OutParts.TurretRoot);
		OutParts.BarrelPivot->RegisterComponent();
		OutParts.BarrelPivot->SetRelativeLocation(FVector(70.0, 0.0, 22.0));
		Disc(MatMantlet,{0,0,0},39,52,Axle);
		Disc(MatHullUpper,{15,0,0},29,28,Along);
		Disc(MatTrack,{32,0,0},22,15,Along);
		const double Bore=bT55?11.:13.;
		const double Extractor=bT55?218.:136.;
		Disc(MatHull,{60,0,0},Bore+3,58,Along);
		Disc(MatWheel,{166,0,0},Bore,156,Along);
		Disc(MatMantlet,{Extractor,0,0},Bore+7,32,Along);
		for (double X : {Extractor-15.,Extractor+15.}) Disc(MatBarrel,{X,0,0},Bore+8,2,Along);
		Disc(MatBarrel,{241,0,0},Bore+1,7,Along);
		Disc(MatDark,{244.6,0,0},Bore-2,0.6,Along);
		Assemble(OutParts.BarrelPivot,TEXT("Gun"));
		UE_LOG(LogTemp,Display,TEXT("[P10] Tank %s model=%s instances=%d batches=%d"),*Owner->GetName(),bT55?TEXT("T-55"):TEXT("T-62"),Details,OutParts.PartCount);
	}

	if (bCreateMarkers)
	{
		// Ground markers: move = flat green disc, aim = hovering red sphere on a short stem.
		OutParts.MoveMarkerRoot = NewObject<USceneComponent>(Owner, TEXT("MoveMarkerRoot"), RF_Transient);
		if (OutParts.MoveMarkerRoot)
		{
			OutParts.MoveMarkerRoot->SetMobility(EComponentMobility::Movable);
			Owner->AddInstanceComponent(OutParts.MoveMarkerRoot);
			OutParts.MoveMarkerRoot->SetupAttachment(SceneRoot);
			OutParts.MoveMarkerRoot->RegisterComponent();
			AddPart(OutParts.MoveMarkerRoot, CylinderMesh, MatMove, FVector(0.0, 0.0, 2.4), FRotator::ZeroRotator, FVector(1.40, 1.40, 0.04), TEXT("MoveMarkerDisc"), true);
			AddPart(OutParts.MoveMarkerRoot, CubeMesh, MatMove, FVector(0.0, 0.0, 5.0), FRotator(0.0, 45.0, 0.0), FVector(0.50, 0.50, 0.025), TEXT("MoveMarkerCore"), true);
			AddPart(OutParts.MoveMarkerRoot, CylinderMesh, MatMove, FVector(0.0, 0.0, 26.0), FRotator::ZeroRotator, FVector(0.14, 0.14, 0.46), TEXT("MoveMarkerPip"), true);
			OutParts.MoveMarkerRoot->SetVisibility(false, true);
		}
		OutParts.AimMarkerRoot = NewObject<USceneComponent>(Owner, TEXT("AimMarkerRoot"), RF_Transient);
		if (OutParts.AimMarkerRoot)
		{
			OutParts.AimMarkerRoot->SetMobility(EComponentMobility::Movable);
			Owner->AddInstanceComponent(OutParts.AimMarkerRoot);
			OutParts.AimMarkerRoot->SetupAttachment(SceneRoot);
			OutParts.AimMarkerRoot->RegisterComponent();
			AddPart(OutParts.AimMarkerRoot, CylinderMesh, MatAim, FVector(0.0, 0.0, 14.0), FRotator::ZeroRotator, FVector(0.10, 0.10, 0.28), TEXT("AimMarkerStem"), true);
			AddPart(OutParts.AimMarkerRoot, SphereMesh, MatAim, FVector(0.0, 0.0, 46.0), FRotator::ZeroRotator, FVector(0.46, 0.46, 0.46), TEXT("AimMarkerSphere"), true);
			OutParts.AimMarkerRoot->SetVisibility(false, true);
		}
	}

	OutParts.bSuccess = OutParts.PartCount > 0 && OutParts.TurretRoot && OutParts.BarrelPivot;
	return OutParts.bSuccess;
}

// =====================================================================================
// ARTSVehicleLabVehicle
// =====================================================================================

ARTSVehicleLabVehicle::ARTSVehicleLabVehicle()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.bStartWithTickEnabled = true;
	SetCanBeDamaged(false);

	SceneRoot = CreateDefaultSubobject<USceneComponent>(TEXT("SceneRoot"));
	SetRootComponent(SceneRoot);
	SceneRoot->SetMobility(EComponentMobility::Movable);
}

void ARTSVehicleLabVehicle::BeginPlay()
{
	Super::BeginPlay();
	if (!bBuilt)
	{
		BuildVehicle();
	}
	const FString Msg = FString::Printf(
		TEXT("[P8Lab] BeginPlay 装甲车就绪 位置=(%.0f, %.0f) 车体角=%.1f 炮塔世界角=%.1f 部件=%d 场界=±%.0f"),
		GetActorLocation().X, GetActorLocation().Y, BodyYawDeg, TurretYawDeg,
		DynamicMaterials.Num(), BoundsHalfExtent);
	LogEvent(Msg, FLinearColor(0.25f, 1.0f, 0.65f));
}

UMaterialInstanceDynamic* ARTSVehicleLabVehicle::MakeMaterial(const FLinearColor& Color)
{
	if (!BaseShapeMaterial)
	{
		BaseShapeMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	}
	if (!BaseShapeMaterial)
	{
		return nullptr;
	}
	UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(BaseShapeMaterial, this);
	if (Material)
	{
		Material->SetVectorParameterValue(ColorParam, Color);
		DynamicMaterials.Add(Material);
	}
	return Material;
}

UStaticMeshComponent* ARTSVehicleLabVehicle::AddPart(USceneComponent* Parent, UStaticMesh* Mesh, UMaterialInstanceDynamic* Material,
	const FVector& Location, const FRotator& Rotation, const FVector& Scale, const TCHAR* NamePrefix, bool bCastShadow)
{
	if (!Parent || !Mesh)
	{
		return nullptr;
	}
	UStaticMeshComponent* Component = NewObject<UStaticMeshComponent>(this, FName(NamePrefix), RF_Transient);
	if (!Component)
	{
		return nullptr;
	}
	Component->SetMobility(EComponentMobility::Movable);
	Component->SetupAttachment(Parent);
	Component->SetStaticMesh(Mesh);
	if (Material)
	{
		Component->SetMaterial(0, Material);
	}
	Component->SetRelativeLocationAndRotation(Location, Rotation);
	Component->SetRelativeScale3D(Scale);
	Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Component->SetGenerateOverlapEvents(false);
	Component->SetCanEverAffectNavigation(false);
	Component->SetCastShadow(bCastShadow);
	AddInstanceComponent(Component);
	Component->RegisterComponent();
	return Component;
}

void ARTSVehicleLabVehicle::BuildVehicle()
{
	if (bBuilt)
	{
		return;
	}
	FRTSVehicleVisualParts Built;
	if (!FRTSVehicleVisualBuilder::Build(this, SceneRoot, FRTSVehicleVisualBuilder::MakeLabStyle(), true, Built) || !Built.bSuccess)
	{
		LogEvent(TEXT("[P8Lab] 错误：BasicShapes 网格/材质不可用"), FLinearColor::Red);
		return;
	}
	DynamicMaterials.Reset();
	for (UMaterialInstanceDynamic* Material : Built.Materials)
	{
		DynamicMaterials.Add(Material);
	}
	TurretRoot = Built.TurretRoot;
	BarrelPivot = Built.BarrelPivot;
	MoveMarkerRoot = Built.MoveMarkerRoot;
	AimMarkerRoot = Built.AimMarkerRoot;
	bBuilt = true;
	TurretYawDeg = BodyYawDeg;
	TurretRoot->SetRelativeRotation(FRotator::ZeroRotator);
	BarrelPivot->SetRelativeRotation(FRotator::ZeroRotator);
}

void ARTSVehicleLabVehicle::IssueMoveTarget(const FVector2D& Target, bool bFromUser)
{
	if (bDisabled)
	{
		return;
	}
	MoveTarget2D.X = FMath::Clamp(Target.X, -BoundsHalfExtent, BoundsHalfExtent);
	MoveTarget2D.Y = FMath::Clamp(Target.Y, -BoundsHalfExtent, BoundsHalfExtent);
	bHasMoveTarget = true;
	bArrived = false;
	bBlockedBySquad = false;
	if (bFromUser)
	{
		bUserCommanded = true;
	}
	MoveStartTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	UpdateMarkers();
	LogEvent(FString::Printf(TEXT("[P8Lab] 车辆移动 目标=(%.0f, %.0f)%s"), MoveTarget2D.X, MoveTarget2D.Y,
		bFromUser ? TEXT(" 来源=玩家右键") : TEXT(" 来源=系统")), FLinearColor(0.30f, 1.0f, 0.55f));
}

void ARTSVehicleLabVehicle::IssueAimPoint(const FVector2D& Target, bool bFromUser)
{
	if (bDisabled)
	{
		return;
	}
	ClearFireOrder();
	AimPoint2D.X = FMath::Clamp(Target.X, -BoundsHalfExtent, BoundsHalfExtent);
	AimPoint2D.Y = FMath::Clamp(Target.Y, -BoundsHalfExtent, BoundsHalfExtent);
	bHasAimPoint = true;
	bAimAligned = false;
	bAimLockLogged = false;
	if (bFromUser)
	{
		bUserCommanded = true;
	}
	UpdateMarkers();
	LogEvent(FString::Printf(TEXT("[P8Lab] 瞄准指令 目标=(%.0f, %.0f)%s"), AimPoint2D.X, AimPoint2D.Y,
		bFromUser ? TEXT(" 来源=玩家左键") : TEXT(" 来源=系统")), FLinearColor(1.0f, 0.45f, 0.30f));
}

void ARTSVehicleLabVehicle::IssueFireOrder(const FVector2D& Target)
{
	if (bDisabled)
	{
		return;
	}
	FireTarget2D.X = FMath::Clamp(Target.X, -BoundsHalfExtent, BoundsHalfExtent);
	FireTarget2D.Y = FMath::Clamp(Target.Y, -BoundsHalfExtent, BoundsHalfExtent);
	bHasFireOrder = true;
	bHasAimPoint = false;
	bAimAligned = false;
	bAimLockLogged = false;
	bUserCommanded = true;
	UpdateMarkers();
}

void ARTSVehicleLabVehicle::UpdateFireOrderTarget(const FVector2D& Target)
{
	if (!bHasFireOrder)
	{
		return;
	}
	FireTarget2D.X = FMath::Clamp(Target.X, -BoundsHalfExtent, BoundsHalfExtent);
	FireTarget2D.Y = FMath::Clamp(Target.Y, -BoundsHalfExtent, BoundsHalfExtent);
}

void ARTSVehicleLabVehicle::ClearFireOrder()
{
	bHasFireOrder = false;
	if (!bHasAimPoint)
	{
		bAimAligned = false;
	}
	bAimLockLogged = false;
}

void ARTSVehicleLabVehicle::SetDisabled(bool bInDisabled)
{
	bDisabled = bInDisabled;
	if (bDisabled)
	{
		CurrentSpeed = 0.0f;
		bHasMoveTarget = false;
		bArrived = false;
		bBlockedBySquad = false;
		bHasAimPoint = false;
		bHasFireOrder = false;
		bAimAligned = false;
		bAimLockLogged = false;
		if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
		{
			GM->EndVehicleYieldSession(false, GetBodyLocation2D());
		}
		UpdateMarkers();
	}
}

FVector ARTSVehicleLabVehicle::GetMuzzleWorldLocation() const
{
	if (BarrelPivot)
	{
		return BarrelPivot->GetComponentTransform().TransformPosition(FVector(245.0f, 0.0f, 0.0f));
	}
	const FVector Loc = GetActorLocation();
	const float YawRad = FMath::DegreesToRadians(TurretYawDeg);
	return Loc + FVector(FMath::Cos(YawRad) * 245.0f, FMath::Sin(YawRad) * 245.0f, 176.0f);
}

void ARTSVehicleLabVehicle::StopVehicle()
{
	CurrentSpeed = 0.0f;
	bHasMoveTarget = false;
	bArrived = false;
	bBlockedBySquad = false;
	UpdateMarkers();
	if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
	{
		GM->EndVehicleYieldSession(false, GetBodyLocation2D());
	}
	LogEvent(FString::Printf(TEXT("[P8Lab] 停车 位置=(%.0f, %.0f) 车体世界角=%.1f 炮塔世界角=%.1f"),
		GetActorLocation().X, GetActorLocation().Y, BodyYawDeg, TurretYawDeg), FLinearColor(1.0f, 0.85f, 0.30f));
}

void ARTSVehicleLabVehicle::ResetPose()
{
	SetActorLocationAndRotation(VehicleSpawnLocation, FRotator::ZeroRotator, false, nullptr, ETeleportType::TeleportPhysics);
	BodyYawDeg = 0.0f;
	TurretYawDeg = 0.0f;
	BarrelPitchDeg = 0.0f;
	CurrentSpeed = 0.0f;
	bHasMoveTarget = false;
	bArrived = false;
	bHasAimPoint = false;
	bHasFireOrder = false;
	FireTarget2D = FVector2D::ZeroVector;
	bAimAligned = false;
	bAimLockLogged = false;
	bUserCommanded = false;
	bDisabled = false;
	bBlockedBySquad = false;
	MoveStartTime = 0.0;
	if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
	{
		GM->ResetVehicleYieldSession();
	}
	if (TurretRoot)
	{
		TurretRoot->SetRelativeRotation(FRotator::ZeroRotator);
	}
	if (BarrelPivot)
	{
		BarrelPivot->SetRelativeRotation(FRotator::ZeroRotator);
	}
	UpdateMarkers();
}

FVector2D ARTSVehicleLabVehicle::GetBodyLocation2D() const
{
	const FVector Loc = GetActorLocation();
	return FVector2D(Loc.X, Loc.Y);
}

const TCHAR* ARTSVehicleLabVehicle::GetMoveStateLabel() const
{
	if (bDisabled)
	{
		return TEXT("已瘫痪");
	}
	if (bBlockedBySquad)
	{
		return TEXT("受阻");
	}
	if (bArrived)
	{
		return TEXT("已到达");
	}
	if (bHasMoveTarget)
	{
		return TEXT("行驶中");
	}
	if (CurrentSpeed > 1.0f)
	{
		return TEXT("减速中");
	}
	return TEXT("待命");
}

const TCHAR* ARTSVehicleLabVehicle::GetTurretStateLabel() const
{
	if (bDisabled)
	{
		return TEXT("已瘫痪");
	}
	if (bHasFireOrder)
	{
		return bAimAligned ? TEXT("已对准") : TEXT("转向目标");
	}
	if (!bHasAimPoint)
	{
		return TEXT("待命");
	}
	return bAimAligned ? TEXT("瞄准就位") : TEXT("转向中");
}

void ARTSVehicleLabVehicle::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	TickBody(DeltaSeconds);
	TickTurret(DeltaSeconds);
	UpdateMarkers();
}

void ARTSVehicleLabVehicle::LogMoveArrived(const FVector2D& Pos)
{
	LogEvent(FString::Printf(TEXT("[P8Lab] 车辆移动到达 位置=(%.0f, %.0f) 目标=(%.0f, %.0f) 车体世界角=%.1f 炮塔世界角=%.1f 相对角=%.1f 耗时=%.2fs"),
		Pos.X, Pos.Y, MoveTarget2D.X, MoveTarget2D.Y, BodyYawDeg, TurretYawDeg, GetTurretRelativeYaw(),
		GetWorld() ? GetWorld()->GetTimeSeconds() - MoveStartTime : 0.0), FLinearColor(0.20f, 1.0f, 0.75f));
}

void ARTSVehicleLabVehicle::TickBody(float DeltaSeconds)
{
	if (!bBuilt)
	{
		return;
	}
	if (bDisabled)
	{
		CurrentSpeed = 0.0f;
		bBlockedBySquad = false;
		if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
		{
			GM->EndVehicleYieldSession(false, GetBodyLocation2D());
		}
		return;
	}
	if (!bHasMoveTarget || bArrived)
	{
		CurrentSpeed = FMath::Max(0.0f, CurrentSpeed - Deceleration * DeltaSeconds);
		bBlockedBySquad = false;
		if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
		{
			GM->EndVehicleYieldSession(false, GetBodyLocation2D());
		}
		return;
	}

	// Split long frames into bounded substeps (<= 1/60 s) so turning, movement, arrival and
	// squad blocking are integrated and tested step by step instead of once per frame.
	const float ClampedDelta = FMath::Clamp(DeltaSeconds, 0.0f, 4.0f);
	const float MaxSubstep = 1.0f / 60.0f;
	const int32 NumSubsteps = FMath::Clamp(FMath::CeilToInt(ClampedDelta / MaxSubstep), 1, 240);
	const float StepDt = (NumSubsteps > 0) ? (ClampedDelta / static_cast<float>(NumSubsteps)) : 0.0f;

	for (int32 StepIndex = 0; StepIndex < NumSubsteps; ++StepIndex)
	{
		const FVector Loc = GetActorLocation();
		const FVector2D Pos(Loc.X, Loc.Y);
		const FVector2D ToTarget = MoveTarget2D - Pos;
		const float Dist = ToTarget.Size();
		if (Dist <= ArrivalRadius)
		{
			CurrentSpeed = 0.0f;
			bArrived = true;
			bBlockedBySquad = false;
			LogMoveArrived(Pos);
			return;
		}
		if (StepDt <= 0.0f)
		{
			break;
		}

		const float DesiredYaw = FMath::RadiansToDegrees(FMath::Atan2(ToTarget.Y, ToTarget.X));
		const float YawDelta = FMath::FindDeltaAngleDegrees(BodyYawDeg, DesiredYaw);
		const float MaxYawStep = BodyTurnRateDeg * StepDt;
		const float NewBodyYaw = FMath::UnwindDegrees(BodyYawDeg + FMath::Clamp(YawDelta, -MaxYawStep, MaxYawStep));

		const float AbsYawDelta = FMath::Abs(FMath::FindDeltaAngleDegrees(NewBodyYaw, DesiredYaw));
		const float DesiredSpeed = (AbsYawDelta > 55.0f) ? 0.0f : MaxSpeed * FMath::Clamp(1.0f - AbsYawDelta / 110.0f, 0.40f, 1.0f);
		float NewSpeed = CurrentSpeed;
		if (DesiredSpeed > NewSpeed)
		{
			NewSpeed = FMath::Min(DesiredSpeed, NewSpeed + Acceleration * StepDt);
		}
		else
		{
			NewSpeed = FMath::Max(DesiredSpeed, NewSpeed - Deceleration * StepDt);
		}

		// Limit advance while the heading error is large, and never step past the target, so a
		// coarse frame cannot carry the hull around the target and orbit.
		float Advance = (AbsYawDelta > 55.0f) ? 0.0f : NewSpeed * StepDt;
		Advance = FMath::Min(Advance, FMath::Max(0.0f, Dist - ArrivalRadius * 0.5f));

		const float YawRad = FMath::DegreesToRadians(NewBodyYaw);
		FVector2D NewPos = Pos;
		NewPos.X += FMath::Cos(YawRad) * Advance;
		NewPos.Y += FMath::Sin(YawRad) * Advance;
		NewPos.X = FMath::Clamp(NewPos.X, -BoundsHalfExtent, BoundsHalfExtent);
		NewPos.Y = FMath::Clamp(NewPos.Y, -BoundsHalfExtent, BoundsHalfExtent);

		const float PrevBodyYaw = BodyYawDeg;
		bBlockedBySquad = false;
		BodyYawDeg = NewBodyYaw;
		CurrentSpeed = NewSpeed;
		FVector NewLoc = Loc;
		NewLoc.X = NewPos.X;
		NewLoc.Y = NewPos.Y;
		NewLoc.Z = Loc.Z;
		SetActorLocationAndRotation(NewLoc, FRotator(0.0, BodyYawDeg, 0.0));

		// P8: vehicle has absolute priority. The squad yields unilaterally to the swept hull pose;
		// the vehicle never vetoes, stops or slows for infantry.
		if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
		{
			GM->OnVehicleBodyStep(Pos, PrevBodyYaw, NewPos, NewBodyYaw, StepDt);
		}

		if ((MoveTarget2D - NewPos).Size() <= ArrivalRadius)
		{
			CurrentSpeed = 0.0f;
			bArrived = true;
			LogMoveArrived(NewPos);
			if (ARTSVehicleLabGameMode* GM = GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr)
			{
				GM->EndVehicleYieldSession(true, NewPos);
			}
			return;
		}
	}
}

void ARTSVehicleLabVehicle::TickTurret(float DeltaSeconds)
{
	if (!bBuilt || !TurretRoot || !BarrelPivot)
	{
		return;
	}
	if (bDisabled)
	{
		bAimAligned = false;
		return;
	}

	if (bHasAimPoint || bHasFireOrder)
	{
		const bool bTrackingFireOrder = bHasFireOrder;
		const FVector2D TargetPoint = bTrackingFireOrder ? FireTarget2D : AimPoint2D;
		const FVector Loc = GetActorLocation();
		const FVector2D AimVec = TargetPoint - FVector2D(Loc.X, Loc.Y);
		const float AimDist = AimVec.Size();
		bool bYawDone = true;
		bool bPitchDone = true;

		if (AimDist > 1.0f)
		{
			const float DesiredYaw = FMath::RadiansToDegrees(FMath::Atan2(AimVec.Y, AimVec.X));
			const float YawDelta = FMath::FindDeltaAngleDegrees(TurretYawDeg, DesiredYaw);
			const float MaxYawStep = TurretTurnRateDeg * DeltaSeconds;
			TurretYawDeg = FMath::UnwindDegrees(TurretYawDeg + FMath::Clamp(YawDelta, -MaxYawStep, MaxYawStep));
			bYawDone = FMath::Abs(FMath::FindDeltaAngleDegrees(TurretYawDeg, DesiredYaw)) <= 1.0f;

			const float PivotHeight = Loc.Z + 154.0f + 22.0f;
			const float RawPitch = FMath::RadiansToDegrees(FMath::Atan2(-PivotHeight, FMath::Max(AimDist, 1.0f)));
			const float DesiredPitch = FMath::Clamp(RawPitch, MinBarrelPitchDeg, MaxBarrelPitchDeg);
			const float PitchStep = BarrelPitchRateDeg * DeltaSeconds;
			BarrelPitchDeg += FMath::Clamp(DesiredPitch - BarrelPitchDeg, -PitchStep, PitchStep);
			bPitchDone = FMath::Abs(DesiredPitch - BarrelPitchDeg) <= 1.0f;
		}

		const bool bNowAligned = bYawDone && bPitchDone;
		bAimAligned = bNowAligned;
		if (bNowAligned && !bAimLockLogged)
		{
			bAimLockLogged = true;
			LogEvent(FString::Printf(TEXT("[P8Lab] 炮塔瞄准到位 模式=%s 炮塔世界角=%.1f 车体世界角=%.1f 相对角=%.1f 炮管俯仰=%.1f 目标点=(%.0f, %.0f)"),
				bTrackingFireOrder ? TEXT("开火指令") : TEXT("独立瞄准"),
				TurretYawDeg, BodyYawDeg, GetTurretRelativeYaw(), BarrelPitchDeg, TargetPoint.X, TargetPoint.Y),
				FLinearColor(1.0f, 0.55f, 0.15f));
		}
		else if (!bNowAligned)
		{
			bAimLockLogged = false;
		}
	}
	else
	{
		bAimAligned = false;
	}

	TurretRoot->SetRelativeRotation(FRotator(0.0, FMath::FindDeltaAngleDegrees(BodyYawDeg, TurretYawDeg), 0.0));
	BarrelPivot->SetRelativeRotation(FRotator(BarrelPitchDeg, 0.0, 0.0));
}

void ARTSVehicleLabVehicle::UpdateMarkers()
{
	if (MoveMarkerRoot)
	{
		const bool bShowMove = bBuilt && bHasMoveTarget;
		MoveMarkerRoot->SetVisibility(bShowMove, true);
		if (bShowMove)
		{
			MoveMarkerRoot->SetWorldLocation(FVector(MoveTarget2D.X, MoveTarget2D.Y, 1.4));
		}
	}
	if (AimMarkerRoot)
	{
		const bool bShowAim = bBuilt && bHasAimPoint;
		AimMarkerRoot->SetVisibility(bShowAim, true);
		if (bShowAim)
		{
			AimMarkerRoot->SetWorldLocation(FVector(AimPoint2D.X, AimPoint2D.Y, 0.5));
		}
	}
}

void ARTSVehicleLabVehicle::LogEvent(const FString& Line, const FLinearColor& Color)
{
	LastEventText = Line;
	LastEventTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	// Log only: never draw debug strings over the HUD.
	UKismetSystemLibrary::PrintString(this, Line, false, true, Color, 3.5f, P8LabTag);
}

// =====================================================================================
// ARTSVehicleLabHUD
// =====================================================================================

void ARTSVehicleLabHUD::DrawHUD()
{
	Super::DrawHUD();
	if (!Canvas)
	{
		return;
	}
	UWorld* World = GetWorld();
	ARTSVehicleLabGameMode* GM = World ? Cast<ARTSVehicleLabGameMode>(World->GetAuthGameMode()) : nullptr;
	if (!Vehicle.IsValid())
	{
		if (GM && GM->GetVehicle())
		{
			Vehicle = GM->GetVehicle();
		}
		else if (APlayerController* PC = GetOwningPlayerController())
		{
			for (TActorIterator<ARTSVehicleLabVehicle> It(PC->GetWorld()); It; ++It)
			{
				Vehicle = *It;
				break;
			}
		}
	}
	const ARTSVehicleLabVehicle* V = Vehicle.Get();

	const FLinearColor ColPanel(0.012f, 0.018f, 0.026f, 0.78f);
	const FLinearColor ColOrange(1.0f, 0.60f, 0.18f, 1.0f);
	const FLinearColor ColBlue(0.35f, 0.68f, 1.0f, 1.0f);
	const FLinearColor ColBlueDim(0.55f, 0.75f, 0.95f, 1.0f);
	const FLinearColor ColWhite(0.93f, 0.95f, 0.98f, 1.0f);
	const FLinearColor ColGrey(0.66f, 0.72f, 0.79f, 1.0f);
	const FLinearColor ColGreen(0.35f, 1.0f, 0.55f, 1.0f);
	const FLinearColor ColRed(1.0f, 0.38f, 0.32f, 1.0f);
	const FLinearColor ColYellow(1.0f, 0.86f, 0.36f, 1.0f);
	const FLinearColor ColOrangeDim(0.85f, 0.62f, 0.42f, 1.0f);

	const float PanelW = 620.0f;
	const float PanelH = 282.0f;
	const float PanelX = 24.0f;
	const float PanelY = 24.0f;

	FCanvasTileItem Back(FVector2D(PanelX, PanelY), FVector2D(PanelW, PanelH), ColPanel);
	Back.BlendMode = SE_BLEND_Translucent;
	Canvas->DrawItem(Back);
	FCanvasTileItem Accent(FVector2D(PanelX, PanelY), FVector2D(5.0f, PanelH), FLinearColor(1.0f, 0.52f, 0.10f, 0.95f));
	Accent.BlendMode = SE_BLEND_Translucent;
	Canvas->DrawItem(Accent);
	FCanvasTileItem TopLine(FVector2D(PanelX, PanelY), FVector2D(PanelW, 2.0f), FLinearColor(1.0f, 0.52f, 0.10f, 0.85f));
	TopLine.BlendMode = SE_BLEND_Translucent;
	Canvas->DrawItem(TopLine);

	auto DrawLine = [this](const FString& Text, float X, float Y, const FLinearColor& Color, int32 Size)
	{
		UFont* Font = GetLabFont(Size);
		if (!Font)
		{
			return;
		}
		FCanvasTextItem Item(FVector2D(X, Y), FText::FromString(Text), Font, Color);
		Item.EnableShadow(FLinearColor(0.0f, 0.0f, 0.0f, 0.90f), FVector2D(1.0f, 1.0f));
		Canvas->DrawItem(Item);
	};
	auto DrawBar = [this](float X, float Y, float W, float H, float Percent, const FLinearColor& Fill)
	{
		const float Clamped = FMath::Clamp(Percent, 0.0f, 1.0f);
		FCanvasTileItem Bg(FVector2D(X, Y), FVector2D(W, H), FLinearColor(0.10f, 0.12f, 0.15f, 0.95f));
		Bg.BlendMode = SE_BLEND_Translucent;
		Canvas->DrawItem(Bg);
		if (Clamped > 0.001f)
		{
			FCanvasTileItem Bar(FVector2D(X, Y), FVector2D(W * Clamped, H), Fill);
			Bar.BlendMode = SE_BLEND_Translucent;
			Canvas->DrawItem(Bar);
		}
	};

	const float TextX = PanelX + 14.0f;
	float Y = PanelY + 8.0f;
	DrawLine(TEXT("P8-2 反装甲小队 × 装甲车 交火训练场"), TextX, Y, FLinearColor(1.0f, 0.66f, 0.20f), 17);
	Y += 24.0f;
	DrawLine(TEXT("Tab 切换选择 | Space 所选方开火 | 1/2/3 小队→车体 正/侧/后 测试位"), TextX, Y, ColWhite, 12);
	Y += 20.0f;
	DrawLine(TEXT("右键 所选方移动 | 左键 炮塔独立瞄准 | X 取消/停车 | R 重置双方"), TextX, Y, ColWhite, 12);
	Y += 21.0f;

	if (!GM || !V)
	{
		DrawLine(TEXT("等待训练场单位生成..."), TextX, Y, ColGrey, 14);
		return;
	}

	const bool bSelVehicle = !GM->IsSquadSelected();
	DrawLine(TEXT("当前选中："), TextX, Y, ColWhite, 14);
	DrawLine(bSelVehicle ? TEXT("【装甲车】") : TEXT("【蓝色反装甲小队】"), TextX + 72.0f, Y, bSelVehicle ? ColOrange : ColBlue, 14);
	Y += 22.0f;

	const bool bVehDead = GM->IsVehicleDestroyed();
	const FString VehCool = GM->GetVehicleCooldown() > 0.05f ? FString::Printf(TEXT("冷却 %.1fs"), GM->GetVehicleCooldown()) : FString(TEXT("就绪"));
	DrawLine(FString::Printf(TEXT("%s装甲车  HP %.0f/%.0f  %s  移动[%s]"),
		bSelVehicle ? TEXT("> ") : TEXT("  "), GM->GetVehicleHP(), ARTSVehicleLabGameMode::VehicleMaxHP,
		*VehCool, V->GetMoveStateLabel()), TextX, Y, bVehDead ? ColRed : (bSelVehicle ? ColOrange : ColOrangeDim), 14);
	DrawBar(TextX + 440.0f, Y + 3.0f, 150.0f, 10.0f, GM->GetVehicleHP() / ARTSVehicleLabGameMode::VehicleMaxHP, bVehDead ? ColRed : ColOrange);
	Y += 21.0f;

	const FString FireSuffix = V->HasFireOrder()
		? (V->IsFireOrderAligned() ? FString(TEXT("  开火指令[已对准]")) : FString(TEXT("  开火指令[转向目标]")))
		: FString();
	DrawLine(FString::Printf(TEXT("    车体角 %.1f°  炮塔世界角 %.1f°  相对角 %.1f°  炮塔[%s]%s"),
		V->GetBodyYaw(), V->GetTurretYaw(), V->GetTurretRelativeYaw(), V->GetTurretStateLabel(), *FireSuffix),
		TextX, Y, ColGrey, 12);
	Y += 20.0f;

	const bool bSquadDead = GM->IsSquadDestroyed();
	const FString SquadCool = GM->GetSquadCooldown() > 0.05f ? FString::Printf(TEXT("冷却 %.1fs"), GM->GetSquadCooldown()) : FString(TEXT("就绪"));
	DrawLine(FString::Printf(TEXT("%s蓝色反装甲小队  HP %.0f/%.0f  %s  状态[%s]"),
		!bSelVehicle ? TEXT("> ") : TEXT("  "), GM->GetSquadHP(), ARTSVehicleLabGameMode::SquadMaxHP,
		*SquadCool, GM->GetSquadStateLabel()), TextX, Y, bSquadDead ? ColRed : (!bSelVehicle ? ColBlue : ColBlueDim), 14);
	DrawBar(TextX + 440.0f, Y + 3.0f, 150.0f, 10.0f, GM->GetSquadHP() / ARTSVehicleLabGameMode::SquadMaxHP, bSquadDead ? ColRed : ColBlue);
	Y += 21.0f;

	const FVector2D SCenter = GM->GetSquadCenter2D();
	const FString MoveLabel = GM->IsSquadMoving() ? FString::Printf(TEXT("→%s"), *GM->GetSquadMoveLabel()) : FString(TEXT("无"));
	DrawLine(FString::Printf(TEXT("    中心 (%.0f, %.0f)  朝向 %.1f°  移动[%s]  成员 #0 #1 #2"),
		SCenter.X, SCenter.Y, GM->GetSquadYaw(), *MoveLabel), TextX, Y, ColGrey, 12);
	Y += 21.0f;

	const FString HitText = GM->GetLastCombatText().IsEmpty() ? FString(TEXT("尚无开火")) : GM->GetLastCombatText();
	DrawLine(FString::Printf(TEXT("上次命中：%s"), *HitText), TextX, Y, GM->GetLastCombatColor(), 13);
	Y += 22.0f;

	if (!GM->GetNoteText().IsEmpty() && World->GetTimeSeconds() - GM->GetNoteTime() <= 5.0)
	{
		DrawLine(FString::Printf(TEXT("提示：%s"), *GM->GetNoteText()), TextX, Y, ColYellow, 12);
	}
	Y += 20.0f;

	DrawLine(TEXT("规则：穿深90  等效=基础/cos(斜角)  前150 侧70 后45 顶20(仅规则自检)"), TextX, Y, ColGrey, 11);
	Y += 17.0f;
	DrawLine(TEXT("伤害：侧34 后55 顶70(仅自检) 正面不穿0；步兵无装甲 前25侧35后45；地面平射不含顶部"), TextX, Y, ColGrey, 11);
	(void)ColGreen;
}

// =====================================================================================
// ARTSVehicleLabController
// =====================================================================================

ARTSVehicleLabController::ARTSVehicleLabController()
{
	bShowMouseCursor = true;
	bEnableClickEvents = false;
	bEnableMouseOverEvents = false;
}

void ARTSVehicleLabController::BeginPlay()
{
	Super::BeginPlay();
	bShowMouseCursor = true;
	FInputModeGameAndUI Mode;
	Mode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
	Mode.SetHideCursorDuringCapture(false);
	SetInputMode(Mode);
	if (PlayerCameraManager && PlayerCameraManager->PendingViewTarget.Target == nullptr && GetViewTarget() == GetPawn())
	{
		for (TActorIterator<ACameraActor> It(GetWorld()); It; ++It)
		{
			SetViewTarget(*It);
			break;
		}
	}
}

void ARTSVehicleLabController::SetupInputComponent()
{
	Super::SetupInputComponent();
	if (InputComponent)
	{
		InputComponent->BindKey(EKeys::RightMouseButton, IE_Pressed, this, &ARTSVehicleLabController::OnRightClick);
		InputComponent->BindKey(EKeys::LeftMouseButton, IE_Pressed, this, &ARTSVehicleLabController::OnLeftClick);
		InputComponent->BindKey(EKeys::X, IE_Pressed, this, &ARTSVehicleLabController::OnStopPressed);
		InputComponent->BindKey(EKeys::R, IE_Pressed, this, &ARTSVehicleLabController::OnResetPressed);
		InputComponent->BindKey(EKeys::Tab, IE_Pressed, this, &ARTSVehicleLabController::OnTabPressed);
		InputComponent->BindKey(EKeys::SpaceBar, IE_Pressed, this, &ARTSVehicleLabController::OnFirePressed);
		InputComponent->BindKey(EKeys::One, IE_Pressed, this, &ARTSVehicleLabController::OnTestPos1Pressed);
		InputComponent->BindKey(EKeys::Two, IE_Pressed, this, &ARTSVehicleLabController::OnTestPos2Pressed);
		InputComponent->BindKey(EKeys::Three, IE_Pressed, this, &ARTSVehicleLabController::OnTestPos3Pressed);
	}
}

ARTSVehicleLabVehicle* ARTSVehicleLabController::FindVehicle() const
{
	for (TActorIterator<ARTSVehicleLabVehicle> It(GetWorld()); It; ++It)
	{
		return *It;
	}
	return nullptr;
}

ARTSVehicleLabGameMode* ARTSVehicleLabController::FindLabGameMode() const
{
	return GetWorld() ? Cast<ARTSVehicleLabGameMode>(GetWorld()->GetAuthGameMode()) : nullptr;
}

bool ARTSVehicleLabController::CursorToGround(FVector2D& OutPoint, bool& bOutClamped) const
{
	bOutClamped = false;
	FVector WorldOrigin = FVector::ZeroVector;
	FVector WorldDir = FVector::ZeroVector;
	if (!DeprojectMousePositionToWorld(WorldOrigin, WorldDir))
	{
		return false;
	}
	if (FMath::Abs(WorldDir.Z) < 1.e-4f)
	{
		return false;
	}
	const float T = -WorldOrigin.Z / WorldDir.Z;
	if (T <= 0.0f)
	{
		return false;
	}
	const FVector Hit = WorldOrigin + WorldDir * T;
	OutPoint = FVector2D(Hit.X, Hit.Y);
	const float Extent = ARTSVehicleLabVehicle::BoundsHalfExtent;
	const float ClampedX = FMath::Clamp(OutPoint.X, -Extent, Extent);
	const float ClampedY = FMath::Clamp(OutPoint.Y, -Extent, Extent);
	bOutClamped = (ClampedX != OutPoint.X) || (ClampedY != OutPoint.Y);
	OutPoint = FVector2D(ClampedX, ClampedY);
	return true;
}

void ARTSVehicleLabController::OnRightClick()
{
	FVector2D Point;
	bool bClamped = false;
	if (!CursorToGround(Point, bClamped))
	{
		return;
	}
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		if (GM->IsSquadSelected())
		{
			GM->OrderSquadMoveTo(Point, true);
			return;
		}
	}
	if (ARTSVehicleLabVehicle* V = FindVehicle())
	{
		V->IssueMoveTarget(Point, true);
	}
}

void ARTSVehicleLabController::OnLeftClick()
{
	ARTSVehicleLabVehicle* V = FindVehicle();
	FVector2D Point;
	bool bClamped = false;
	if (V && CursorToGround(Point, bClamped))
	{
		V->IssueAimPoint(Point, true);
	}
}

void ARTSVehicleLabController::OnStopPressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->CancelSelected();
		return;
	}
	if (ARTSVehicleLabVehicle* V = FindVehicle())
	{
		V->StopVehicle();
	}
}

void ARTSVehicleLabController::OnResetPressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->ResetBothSides();
		return;
	}
	if (ARTSVehicleLabVehicle* V = FindVehicle())
	{
		V->ResetPose();
	}
}

void ARTSVehicleLabController::OnTabPressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->ToggleSelection();
	}
}

void ARTSVehicleLabController::OnFirePressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->RequestFireSelected();
	}
}

void ARTSVehicleLabController::OnTestPos1Pressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->OrderSquadToTestPosition(0);
	}
}

void ARTSVehicleLabController::OnTestPos2Pressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->OrderSquadToTestPosition(1);
	}
}

void ARTSVehicleLabController::OnTestPos3Pressed()
{
	if (ARTSVehicleLabGameMode* GM = FindLabGameMode())
	{
		GM->OrderSquadToTestPosition(2);
	}
}

// =====================================================================================
// ARTSVehicleLabGameMode
// =====================================================================================

const FVector ARTSVehicleLabGameMode::CameraLocation(-1350.0, -1250.0, 1400.0);
const FRotator ARTSVehicleLabGameMode::CameraRotation =
	FRotationMatrix::MakeFromX(FVector(430.0, -220.0, 120.0) - ARTSVehicleLabGameMode::CameraLocation).Rotator();

ARTSVehicleLabGameMode::ARTSVehicleLabGameMode()
{
	DefaultPawnClass = nullptr;
	PlayerControllerClass = ARTSVehicleLabController::StaticClass();
	HUDClass = ARTSVehicleLabHUD::StaticClass();
	PrimaryActorTick.bCanEverTick = true;
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberPos[i] = SquadFrontSlots[i];
		SquadMemberGoal[i] = SquadFrontSlots[i];
	}
}

void ARTSVehicleLabGameMode::StartPlay()
{
	Super::StartPlay();
	SpawnArena();
	SpawnVehicleAndCamera();
	BuildSquad();
	BuildTracersAndFX();

	VehicleHP = VehicleMaxHP;
	VehicleCooldown = 0.0f;
	SquadHP = SquadMaxHP;
	SquadCooldown = 0.0f;
	bVehicleDestroyed = false;
	bSquadDestroyed = false;
	bSquadSelected = false;
	LastCombatText.Empty();
	LastCombatColor = FLinearColor(0.9f, 0.92f, 0.96f);
	LastCombatTime = -100.0;
	NoteText.Empty();
	NoteTime = -100.0;
	VehicleTracerUntil = 0.0f;
	SquadTracerUntil = 0.0f;
	ResetSquadState();
	UpdateSquadVisuals();

	if (APlayerController* PC = GetWorld() ? GetWorld()->GetFirstPlayerController() : nullptr)
	{
		if (CameraActor)
		{
			PC->SetViewTarget(CameraActor);
		}
	}

	LogP8(FString::Printf(
		TEXT("[P8Lab] 启动 场界=±%.0f 装甲车初始=(%.0f, %.0f) 车体角=0.0 炮塔世界角=0.0 小队初始=(440,-120)(470,0)(440,120) 朝向=180.0 键位=Tab切换/Space开火/1正2侧3后/右键移动/左键瞄准/X取消停车/R重置"),
		ARTSVehicleLabVehicle::BoundsHalfExtent, VehicleSpawnLocation.X, VehicleSpawnLocation.Y),
		FLinearColor(1.0f, 0.85f, 0.35f));

	RunStartupSelfCheck();
}

void ARTSVehicleLabGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	const float Now = World->GetTimeSeconds();

	if (VehicleCooldown > 0.0f)
	{
		VehicleCooldown = FMath::Max(0.0f, VehicleCooldown - DeltaSeconds);
	}
	if (SquadCooldown > 0.0f)
	{
		SquadCooldown = FMath::Max(0.0f, SquadCooldown - DeltaSeconds);
	}
	if (VehicleTracer && VehicleTracerUntil > 0.0f && Now >= VehicleTracerUntil)
	{
		VehicleTracer->SetVisibility(false);
		VehicleTracerUntil = 0.0f;
	}
	if (SquadTracer && SquadTracerUntil > 0.0f && Now >= SquadTracerUntil)
	{
		SquadTracer->SetVisibility(false);
		SquadTracerUntil = 0.0f;
	}

	if (Vehicle && Vehicle->HasFireOrder())
	{
		if (bVehicleDestroyed || bSquadDestroyed)
		{
			Vehicle->ClearFireOrder();
		}
		else
		{
			Vehicle->UpdateFireOrderTarget(GetSquadCenter2D());
			if (VehicleCooldown <= 0.0f && Vehicle->IsFireOrderAligned())
			{
				FireVehicleAtSquad();
			}
		}
	}

	TickSquadMovement(DeltaSeconds);

	if (CameraActor)
	{
		if (APlayerController* PC = World->GetFirstPlayerController())
		{
			if (PC->GetViewTarget() != CameraActor)
			{
				PC->SetViewTarget(CameraActor);
			}
		}
	}
}

FP8ArmorOutcome ARTSVehicleLabGameMode::ResolveArmorRule(const FString& ZoneLabel, float ObliquityDeg, bool bArmoredTarget)
{
	FP8ArmorOutcome Out;
	Out.ZoneLabel = ZoneLabel;
	Out.ObliquityDeg = ObliquityDeg;
	const float CosObliquity = FMath::Max(FMath::Cos(FMath::DegreesToRadians(ObliquityDeg)), 0.1f);
	if (bArmoredTarget)
	{
		float BaseArmor = 150.0f;
		float ZoneDamage = 20.0f;
		if (ZoneLabel == TEXT("侧面"))
		{
			BaseArmor = 70.0f;
			ZoneDamage = 34.0f;
		}
		else if (ZoneLabel == TEXT("后部"))
		{
			BaseArmor = 45.0f;
			ZoneDamage = 55.0f;
		}
		else if (ZoneLabel == TEXT("顶部"))
		{
			BaseArmor = 20.0f;
			ZoneDamage = 70.0f;
		}
		Out.EffectiveArmor = BaseArmor / CosObliquity;
		Out.bPenetrated = PenetrationPower > Out.EffectiveArmor;
		Out.Damage = Out.bPenetrated ? ZoneDamage : 0.0f;
	}
	else
	{
		// Infantry: no armor, always penetrated; directional damage only.
		Out.EffectiveArmor = 0.0f;
		Out.bPenetrated = true;
		float ZoneDamage = 25.0f;
		if (ZoneLabel == TEXT("侧面"))
		{
			ZoneDamage = 35.0f;
		}
		else if (ZoneLabel == TEXT("后部"))
		{
			ZoneDamage = 45.0f;
		}
		else if (ZoneLabel == TEXT("顶部"))
		{
			ZoneDamage = 50.0f;
		}
		Out.Damage = ZoneDamage;
	}
	Out.ResultLabel = Out.bPenetrated ? TEXT("击穿") : TEXT("未击穿");
	return Out;
}

FP8ArmorOutcome ARTSVehicleLabGameMode::EvaluateArmor(const FVector2D& TargetPos, float TargetYawDeg, const FVector2D& ShooterPos, bool bArmoredTarget)
{
	// Directional armor uses the actual shooter position and the target hull/body yaw, never the turret or slot key.
	const FVector2D Rel = ShooterPos - TargetPos;
	const FVector2D Local = Rel.GetRotated(-TargetYawDeg);
	const float AbsTheta = FMath::Abs(FMath::RadiansToDegrees(FMath::Atan2(Local.Y, Local.X)));
	FString ZoneLabel;
	float ObliquityDeg = 0.0f;
	if (AbsTheta <= 45.0f)
	{
		ZoneLabel = TEXT("正面");
		ObliquityDeg = AbsTheta;
	}
	else if (AbsTheta >= 135.0f)
	{
		ZoneLabel = TEXT("后部");
		ObliquityDeg = 180.0f - AbsTheta;
	}
	else
	{
		ZoneLabel = TEXT("侧面");
		ObliquityDeg = FMath::Abs(AbsTheta - 90.0f);
	}
	return ResolveArmorRule(ZoneLabel, ObliquityDeg, bArmoredTarget);
}

FP8ArmorOutcome ARTSVehicleLabGameMode::EvaluateTopRule(bool bArmoredTarget)
{
	// Top armor is only exercised by the pure rule self check; live fire is ground-level and never hits the roof.
	return ResolveArmorRule(TEXT("顶部"), 0.0f, bArmoredTarget);
}

void ARTSVehicleLabGameMode::LogP8(const FString& Line, const FLinearColor& Color)
{
	// Log only: PrintString must never draw over the HUD.
	UKismetSystemLibrary::PrintString(this, Line, false, true, Color, 4.0f, P8LabTag);
}

void ARTSVehicleLabGameMode::SetNote(const FString& Text)
{
	NoteText = Text;
	NoteTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
}

void ARTSVehicleLabGameMode::SpawnArena()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (It->ActorHasTag(FName(TEXT("P8LabArena"))))
		{
			ArenaActor = *It;
			return;
		}
	}
	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UMaterialInterface* BaseMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	if (!CubeMesh || !BaseMaterial)
	{
		UKismetSystemLibrary::PrintString(this, TEXT("[P8Lab] 错误：场景基础网格/材质缺失"), false, true, FLinearColor::Red, 3.0f, P8LabTag);
		return;
	}

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Params.Name = FName(TEXT("P8LabArena"));
	AActor* Arena = World->SpawnActor<AActor>(AActor::StaticClass(), FTransform::Identity, Params);
	if (!Arena)
	{
		return;
	}
	Arena->SetFlags(RF_Transient);
	Arena->Tags.Add(FName(TEXT("P8LabArena")));
	Arena->SetCanBeDamaged(false);
	ArenaActor = Arena;

	USceneComponent* ArenaRoot = NewObject<USceneComponent>(Arena, TEXT("P8LabArenaRoot"), RF_Transient);
	if (!ArenaRoot)
	{
		return;
	}
	ArenaRoot->SetMobility(EComponentMobility::Movable);
	ArenaRoot->SetCanEverAffectNavigation(false);
	Arena->SetRootComponent(ArenaRoot);
	Arena->AddInstanceComponent(ArenaRoot);
	ArenaRoot->RegisterComponent();
	Arena->SetActorLocation(FVector::ZeroVector);

	const auto MakeMat = [Arena, BaseMaterial](const FLinearColor& Color) -> UMaterialInstanceDynamic*
	{
		UMaterialInstanceDynamic* Mat = UMaterialInstanceDynamic::Create(BaseMaterial, Arena);
		if (Mat)
		{
			Mat->SetVectorParameterValue(ColorParam, Color);
		}
		return Mat;
	};
	UMaterialInstanceDynamic* MatPad = MakeMat(FLinearColor(0.13f, 0.16f, 0.20f));
	UMaterialInstanceDynamic* MatLine = MakeMat(FLinearColor(0.035f, 0.04f, 0.05f));
	UMaterialInstanceDynamic* MatFrame = MakeMat(FLinearColor(1.0f, 0.55f, 0.05f));
	UMaterialInstanceDynamic* MatPost = MakeMat(FLinearColor(0.10f, 0.75f, 0.95f));
	if (!MatPad || !MatLine || !MatFrame || !MatPost)
	{
		return;
	}

	const auto AddArenaPart = [Arena, ArenaRoot](UStaticMesh* Mesh, UMaterialInterface* Mat, const FVector& Loc, const FVector& Scale,
		const TCHAR* Name, bool bCastShadow) -> UStaticMeshComponent*
	{
		if (!Mesh || !Mat)
		{
			return nullptr;
		}
		UStaticMeshComponent* Comp = NewObject<UStaticMeshComponent>(Arena, FName(Name), RF_Transient);
		if (!Comp)
		{
			return nullptr;
		}
		Comp->SetMobility(EComponentMobility::Movable);
		Comp->SetupAttachment(ArenaRoot);
		Comp->SetStaticMesh(Mesh);
		Comp->SetMaterial(0, Mat);
		Comp->SetRelativeLocation(Loc);
		Comp->SetRelativeScale3D(Scale);
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Comp->SetGenerateOverlapEvents(false);
		Comp->SetCanEverAffectNavigation(false);
		Comp->SetCastShadow(bCastShadow);
		Arena->AddInstanceComponent(Comp);
		Comp->RegisterComponent();
		return Comp;
	};

	const float Extent = ARTSVehicleLabVehicle::BoundsHalfExtent;
	const float Side = Extent * 2.0f;
	// Raised concrete pad on z=0 floor (top face at z=1.0).
	AddArenaPart(CubeMesh, MatPad, FVector(0.0, 0.0, 0.5), FVector(Side / 100.0f, Side / 100.0f, 0.10), TEXT("ArenaPad"), false);
	// Centre cross lines for motion reference.
	AddArenaPart(CubeMesh, MatLine, FVector(0.0, 0.0, 1.03), FVector(Side / 100.0f, 0.10, 0.02), TEXT("ArenaLineX"), false);
	AddArenaPart(CubeMesh, MatLine, FVector(0.0, 0.0, 1.03), FVector(0.10, Side / 100.0f, 0.02), TEXT("ArenaLineY"), false);
	// Boundary frame at +-2400.
	const float WallH = 48.0f;
	const float WallT = 22.0f;
	AddArenaPart(CubeMesh, MatFrame, FVector(Extent, 0.0, 1.0 + WallH * 0.5), FVector(0.22, Side / 100.0f + 0.22, WallH / 100.0f), TEXT("ArenaWallPX"), true);
	AddArenaPart(CubeMesh, MatFrame, FVector(-Extent, 0.0, 1.0 + WallH * 0.5), FVector(0.22, Side / 100.0f + 0.22, WallH / 100.0f), TEXT("ArenaWallNX"), true);
	AddArenaPart(CubeMesh, MatFrame, FVector(0.0, Extent, 1.0 + WallH * 0.5), FVector(Side / 100.0f + 0.22, 0.22, WallH / 100.0f), TEXT("ArenaWallPY"), true);
	AddArenaPart(CubeMesh, MatFrame, FVector(0.0, -Extent, 1.0 + WallH * 0.5), FVector(Side / 100.0f + 0.22, 0.22, WallH / 100.0f), TEXT("ArenaWallNY"), true);
	const float PostScale = WallT / 100.0f * 1.6f;
	for (int32 Corner = 0; Corner < 4; ++Corner)
	{
		const float CX = (Corner & 1) ? Extent : -Extent;
		const float CY = (Corner & 2) ? Extent : -Extent;
		const FString PostName = FString::Printf(TEXT("ArenaCornerPost%d"), Corner);
		AddArenaPart(CubeMesh, MatPost, FVector(CX, CY, 1.0 + 42.0), FVector(PostScale, PostScale, 0.84), *PostName, true);
	}
}

void ARTSVehicleLabGameMode::SpawnVehicleAndCamera()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Vehicle = World->SpawnActor<ARTSVehicleLabVehicle>(ARTSVehicleLabVehicle::StaticClass(),
		FTransform(FRotator::ZeroRotator, VehicleSpawnLocation), Params);
	if (Vehicle)
	{
		Vehicle->Tags.Add(P8LabTag);
	}

	CameraActor = World->SpawnActor<ACameraActor>(ACameraActor::StaticClass(), FTransform(CameraRotation, CameraLocation), Params);
	if (CameraActor)
	{
		CameraActor->Tags.Add(P8LabTag);
		if (UCameraComponent* Cam = CameraActor->GetCameraComponent())
		{
			Cam->SetFieldOfView(CameraFieldOfView);
			Cam->SetConstraintAspectRatio(false);
		}
	}
}

void ARTSVehicleLabGameMode::BuildSquad()
{
	UWorld* World = GetWorld();
	if (!World || bSquadBuilt)
	{
		return;
	}
	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UStaticMesh* CylinderMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	UStaticMesh* SphereMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	BaseShapeMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	if (!CubeMesh || !CylinderMesh || !SphereMesh || !BaseShapeMaterial)
	{
		LogP8(TEXT("[P8Lab] 错误：小队基础网格/材质缺失"), FLinearColor::Red);
		return;
	}

	FActorSpawnParameters Params;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	Params.Name = FName(TEXT("P8LabSquad"));
	SquadActor = World->SpawnActor<AActor>(AActor::StaticClass(), FTransform::Identity, Params);
	if (!SquadActor)
	{
		return;
	}
	SquadActor->SetFlags(RF_Transient);
	SquadActor->Tags.Add(FName(TEXT("P8LabSquad")));
	SquadActor->SetCanBeDamaged(false);

	USceneComponent* SquadRoot = NewObject<USceneComponent>(SquadActor, TEXT("P8LabSquadRoot"), RF_Transient);
	if (!SquadRoot)
	{
		return;
	}
	SquadRoot->SetMobility(EComponentMobility::Movable);
	SquadRoot->SetCanEverAffectNavigation(false);
	SquadActor->SetRootComponent(SquadRoot);
	SquadActor->AddInstanceComponent(SquadRoot);
	SquadRoot->RegisterComponent();
	SquadActor->SetActorLocation(FVector::ZeroVector);

	const auto MakeTrackedMat = [this](const FLinearColor& Color) -> UMaterialInstanceDynamic*
	{
		UMaterialInstanceDynamic* Mat = UMaterialInstanceDynamic::Create(BaseShapeMaterial, this);
		if (Mat)
		{
			Mat->SetVectorParameterValue(ColorParam, Color);
			SquadMIDs.Add(Mat);
			SquadMIDBaseColors.Add(Color);
		}
		return Mat;
	};
	UMaterialInstanceDynamic* MatBody = MakeTrackedMat(FLinearColor(0.07f, 0.30f, 0.95f));
	UMaterialInstanceDynamic* MatLeg = MakeTrackedMat(FLinearColor(0.05f, 0.12f, 0.32f));
	UMaterialInstanceDynamic* MatHead = MakeTrackedMat(FLinearColor(0.30f, 0.58f, 1.0f));
	UMaterialInstanceDynamic* MatTube = MakeTrackedMat(FLinearColor(0.16f, 0.18f, 0.22f));
	UMaterialInstanceDynamic* MatTip = MakeTrackedMat(FLinearColor(1.0f, 0.42f, 0.08f));
	if (!MatBody || !MatLeg || !MatHead || !MatTube || !MatTip)
	{
		LogP8(TEXT("[P8Lab] 错误：小队材质创建失败"), FLinearColor::Red);
		return;
	}

	const auto AddPart = [this](USceneComponent* Parent, UStaticMesh* Mesh, UMaterialInstanceDynamic* Mat,
		const FVector& Loc, const FRotator& Rot, const FVector& Scale, const FString& Name) -> void
	{
		if (!Parent || !Mesh)
		{
			return;
		}
		UStaticMeshComponent* Comp = NewObject<UStaticMeshComponent>(SquadActor, FName(*Name), RF_Transient);
		if (!Comp)
		{
			return;
		}
		Comp->SetMobility(EComponentMobility::Movable);
		Comp->SetupAttachment(Parent);
		Comp->SetStaticMesh(Mesh);
		if (Mat)
		{
			Comp->SetMaterial(0, Mat);
		}
		Comp->SetRelativeLocationAndRotation(Loc, Rot);
		Comp->SetRelativeScale3D(Scale);
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Comp->SetGenerateOverlapEvents(false);
		Comp->SetCanEverAffectNavigation(false);
		Comp->SetCastShadow(true);
		SquadActor->AddInstanceComponent(Comp);
		Comp->RegisterComponent();
		SquadMeshComps.Add(Comp);
	};

	// Three grey-box anti-armor troopers: head + body + shoulder launcher tube in blue team colors.
	for (int32 i = 0; i < 3; ++i)
	{
		USceneComponent* MemberRoot = NewObject<USceneComponent>(SquadActor, FName(*FString::Printf(TEXT("SquadMemberRoot%d"), i)), RF_Transient);
		if (!MemberRoot)
		{
			continue;
		}
		MemberRoot->SetMobility(EComponentMobility::Movable);
		MemberRoot->SetCanEverAffectNavigation(false);
		MemberRoot->SetupAttachment(SquadRoot);
		SquadActor->AddInstanceComponent(MemberRoot);
		MemberRoot->RegisterComponent();
		SquadMemberRoots.Add(MemberRoot);
		MemberRoot->SetWorldLocationAndRotation(FVector(SquadFrontSlots[i].X, SquadFrontSlots[i].Y, SquadGroundZ), FRotator(0.0, 180.0, 0.0));

		// Legs.
		AddPart(MemberRoot, CubeMesh, MatLeg, FVector(0.0, 0.0, 32.0), FRotator::ZeroRotator, FVector(0.24, 0.30, 0.60),
			FString::Printf(TEXT("Squad%d_Legs"), i));
		// Torso / body.
		AddPart(MemberRoot, CubeMesh, MatBody, FVector(0.0, 0.0, 88.0), FRotator::ZeroRotator, FVector(0.36, 0.48, 0.52),
			FString::Printf(TEXT("Squad%d_Body"), i));
		// Head.
		AddPart(MemberRoot, SphereMesh, MatHead, FVector(0.0, 0.0, 128.0), FRotator::ZeroRotator, FVector(0.26, 0.26, 0.26),
			FString::Printf(TEXT("Squad%d_Head"), i));
		// Shoulder launcher tube along local +X (forward).
		AddPart(MemberRoot, CylinderMesh, MatTube, FVector(35.0, 30.0, 122.0), FRotator(90.0, 0.0, 0.0), FVector(0.18, 0.18, 1.40),
			FString::Printf(TEXT("Squad%d_Launcher"), i));
		// Launcher rear cap and warhead tip.
		AddPart(MemberRoot, CylinderMesh, MatTube, FVector(-38.0, 30.0, 122.0), FRotator(90.0, 0.0, 0.0), FVector(0.24, 0.24, 0.14),
			FString::Printf(TEXT("Squad%d_LauncherCap"), i));
		AddPart(MemberRoot, SphereMesh, MatTip, FVector(108.0, 30.0, 122.0), FRotator::ZeroRotator, FVector(0.16, 0.16, 0.16),
			FString::Printf(TEXT("Squad%d_WarheadTip"), i));
	}
	bSquadBuilt = true;
}

void ARTSVehicleLabGameMode::BuildTracersAndFX()
{
	if (!BaseShapeMaterial)
	{
		BaseShapeMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));
	}
	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	USceneComponent* Parent = ArenaActor ? ArenaActor->GetRootComponent() : nullptr;
	if (!CubeMesh || !BaseShapeMaterial || !Parent)
	{
		return;
	}
	const auto MakeTracer = [this, CubeMesh, Parent](const FLinearColor& Color, const TCHAR* Name) -> UStaticMeshComponent*
	{
		UMaterialInstanceDynamic* Mat = UMaterialInstanceDynamic::Create(BaseShapeMaterial, this);
		if (!Mat)
		{
			return nullptr;
		}
		Mat->SetVectorParameterValue(ColorParam, Color);
		UStaticMeshComponent* Comp = NewObject<UStaticMeshComponent>(this, FName(Name), RF_Transient);
		if (!Comp)
		{
			return nullptr;
		}
		Comp->SetMobility(EComponentMobility::Movable);
		Comp->SetupAttachment(Parent);
		Comp->SetStaticMesh(CubeMesh);
		Comp->SetMaterial(0, Mat);
		Comp->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Comp->SetGenerateOverlapEvents(false);
		Comp->SetCanEverAffectNavigation(false);
		Comp->SetCastShadow(false);
		AddInstanceComponent(Comp);
		Comp->RegisterComponent();
		Comp->SetVisibility(false);
		return Comp;
	};
	VehicleTracer = MakeTracer(FLinearColor(1.0f, 0.82f, 0.20f), TEXT("P8VehicleTracer"));
	SquadTracer = MakeTracer(FLinearColor(1.0f, 0.30f, 0.08f), TEXT("P8SquadTracer"));
}

void ARTSVehicleLabGameMode::ResetSquadState()
{
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberPos[i] = SquadFrontSlots[i];
		SquadMemberGoal[i] = SquadFrontSlots[i];
	}
	SquadYawDeg = 180.0f;
	SquadMoveCenter = FVector2D(450.0f, 0.0f);
	SquadMoveLabel = TEXT("正面测试位");
	for (int32 i = 0; i < 3; ++i)
	{
		SquadYieldSide[i] = 0;
		SquadMemberPath[i].Reset();
		SquadMemberWaypoint[i] = 0;
		SquadMemberVel[i] = FVector2D::ZeroVector;
		SquadMemberLastHullPos[i] = FVector2D::ZeroVector;
		SquadMemberLastHullYaw[i] = 0.0f;
		SquadMemberReplanCooldown[i] = 0.0f;
		SquadMemberValidateTimer[i] = 0.0f;
		SquadMemberStallSeconds[i] = 0.0f;
		bSquadMemberNoPath[i] = false;
	}
	bSquadDetourUsed = false;
	SquadReplanCount = 0;
	SquadPathFailCount = 0;
	SquadOrcaCalls = 0;
	SquadOrcaChanged = 0;
	SquadOrcaInfeasible = 0;
	SquadOrcaUnchanged = 0;
	SquadOrcaMaxDelta = 0.0f;
	SquadMoveYieldStats.Reset();
	VehicleYieldStats.Reset();
	bSquadHasMoveOrder = false;
	bSquadMoving = false;
	bSquadArrived = true;
	SquadMoveStartTime = 0.0;
	SquadHP = SquadMaxHP;
	SquadCooldown = 0.0f;
	bSquadDestroyed = false;
	ApplySquadTint(false);
}

void ARTSVehicleLabGameMode::ApplySquadTint(bool bDestroyed)
{
	for (int32 i = 0; i < SquadMIDs.Num(); ++i)
	{
		if (SquadMIDs[i])
		{
			const FLinearColor Base = SquadMIDBaseColors.IsValidIndex(i) ? SquadMIDBaseColors[i] : FLinearColor(0.10f, 0.32f, 0.90f);
			const FLinearColor Color = bDestroyed ? FLinearColor(0.14f, 0.15f, 0.17f, 1.0f) : Base;
			SquadMIDs[i]->SetVectorParameterValue(ColorParam, Color);
		}
	}
}

void ARTSVehicleLabGameMode::UpdateSquadVisuals()
{
	for (int32 i = 0; i < SquadMemberRoots.Num() && i < 3; ++i)
	{
		if (SquadMemberRoots[i])
		{
			SquadMemberRoots[i]->SetWorldLocationAndRotation(
				FVector(SquadMemberPos[i].X, SquadMemberPos[i].Y, SquadGroundZ),
				FRotator(0.0, SquadYawDeg, 0.0));
		}
	}
}

void ARTSVehicleLabGameMode::RunStartupSelfCheck()
{
	if (!bRunStartupSelfCheck || bStartupLogged)
	{
		return;
	}
	bStartupLogged = true;

	int32 Passed = 0;
	const int32 Total = 6;
	const auto Check = [this, &Passed](const TCHAR* Name, const FP8ArmorOutcome& Out, bool bExpectPen, float ExpectDamage)
	{
		const bool bOk = (Out.bPenetrated == bExpectPen) && FMath::IsNearlyEqual(Out.Damage, ExpectDamage, 0.01f);
		if (bOk)
		{
			++Passed;
		}
		LogP8(FString::Printf(TEXT("[P8Lab] 自检 %s 分区=%s 斜角=%.1f° 等效=%.1f 穿深=%.0f 结果=%s 伤害=%.0f 期望=%s/%.0f => %s"),
			Name, *Out.ZoneLabel, Out.ObliquityDeg, Out.EffectiveArmor, PenetrationPower, *Out.ResultLabel, Out.Damage,
			bExpectPen ? TEXT("击穿") : TEXT("未击穿"), ExpectDamage, bOk ? TEXT("通过") : TEXT("失败")),
			bOk ? FLinearColor(0.35f, 1.0f, 0.55f) : FLinearColor(1.0f, 0.35f, 0.30f));
	};

	// Read-only: reference target at origin yaw 0, never touches live units.
	const FVector2D RefPos(0.0, 0.0);
	Check(TEXT("正面(垂直)"), EvaluateArmor(RefPos, 0.0f, FVector2D(500.0f, 0.0f), true), false, 0.0f);
	Check(TEXT("侧面(垂直)"), EvaluateArmor(RefPos, 0.0f, FVector2D(0.0f, 500.0f), true), true, 34.0f);
	Check(TEXT("后部(垂直)"), EvaluateArmor(RefPos, 0.0f, FVector2D(-500.0f, 0.0f), true), true, 55.0f);
	const FVector2D ObliqueSide(FMath::Cos(FMath::DegreesToRadians(50.0f)) * 500.0f, FMath::Sin(FMath::DegreesToRadians(50.0f)) * 500.0f);
	Check(TEXT("侧面大斜角(斜角40°)"), EvaluateArmor(RefPos, 0.0f, ObliqueSide, true), false, 0.0f);
	const FVector2D ObliqueRear(FMath::Cos(FMath::DegreesToRadians(150.0f)) * 500.0f, FMath::Sin(FMath::DegreesToRadians(150.0f)) * 500.0f);
	Check(TEXT("后部斜角(斜角30°)"), EvaluateArmor(RefPos, 0.0f, ObliqueRear, true), true, 55.0f);
	Check(TEXT("顶部(仅纯规则测试)"), EvaluateTopRule(true), true, 70.0f);

	const FString Summary = (Passed == Total)
		? FString::Printf(TEXT("[P8Lab] 自检完成 通过=%d/%d 全部通过 (顶部仅纯规则测试；实际交火为地面平射，不含顶部命中)"), Passed, Total)
		: FString::Printf(TEXT("[P8Lab] 自检完成 通过=%d/%d 存在失败项"), Passed, Total);
	LogP8(Summary, Passed == Total ? FLinearColor(0.35f, 1.0f, 0.55f) : FLinearColor(1.0f, 0.35f, 0.30f));
}

const TCHAR* ARTSVehicleLabGameMode::GetSelectedSideLabel() const
{
	return bSquadSelected ? TEXT("蓝色反装甲小队") : TEXT("装甲车");
}

const TCHAR* ARTSVehicleLabGameMode::GetSquadStateLabel() const
{
	if (bSquadDestroyed)
	{
		return TEXT("已瘫痪");
	}
	if (bSquadMoving)
	{
		return TEXT("移动中");
	}
	if (bSquadArrived)
	{
		return TEXT("已到达");
	}
	return TEXT("待命");
}

FVector2D ARTSVehicleLabGameMode::GetSquadCenter2D() const
{
	return (SquadMemberPos[0] + SquadMemberPos[1] + SquadMemberPos[2]) / 3.0f;
}

FVector2D ARTSVehicleLabGameMode::GetSquadMemberPos(int32 Index) const
{
	return (Index >= 0 && Index < 3) ? SquadMemberPos[Index] : FVector2D::ZeroVector;
}

FVector2D ARTSVehicleLabGameMode::ResolvePointOutsideHullRadius(const FVector2D& Point, const FVector2D& HullPos, float HullYawDeg, float Radius) const
{
	const float L = ARTSVehicleLabVehicle::HullHalfLength;
	const float W = ARTSVehicleLabVehicle::HullHalfWidth;
	FVector2D Local = (Point - HullPos).GetRotated(-HullYawDeg);
	const float Ax = FMath::Abs(Local.X);
	const float Ay = FMath::Abs(Local.Y);
	if (Ax <= L && Ay <= W)
	{
		// Center inside the hull box: leave through the nearest inflated face.
		const float OutX = (L + Radius) - Ax;
		const float OutY = (W + Radius) - Ay;
		if (OutX <= OutY)
		{
			Local.X = (Local.X >= 0.0f ? 1.0f : -1.0f) * (L + Radius);
		}
		else
		{
			Local.Y = (Local.Y >= 0.0f ? 1.0f : -1.0f) * (W + Radius);
		}
	}
	else
	{
		const FVector2D Closest(FMath::Clamp(Local.X, -L, L), FMath::Clamp(Local.Y, -W, W));
		const FVector2D V = Local - Closest;
		const float D = V.Size();
		if (D < Radius)
		{
			if (D > 1e-4f)
			{
				Local = Closest + V / D * Radius;
			}
			else
			{
				const float PenX = L - Ax;
				const float PenY = W - Ay;
				if (PenX <= PenY)
				{
					Local.X = (Local.X >= 0.0f ? 1.0f : -1.0f) * (L + Radius);
				}
				else
				{
					Local.Y = (Local.Y >= 0.0f ? 1.0f : -1.0f) * (W + Radius);
				}
			}
		}
	}
	return HullPos + Local.GetRotated(HullYawDeg);
}

FVector2D ARTSVehicleLabGameMode::ResolvePointOutsideHull(const FVector2D& Point, const FVector2D& HullPos, float HullYawDeg) const
{
	return ResolvePointOutsideHullRadius(Point, HullPos, HullYawDeg, InfantryRadius);
}

// Signed net clearance from a soldier center to the real hull outer edge minus the infantry radius.
// Negative values mean the infantry body overlaps the hull.
float ARTSVehicleLabGameMode::SignedClearanceToHull(const FVector2D& Point, const FVector2D& HullPos, float HullYawDeg) const
{
	const FVector2D Local = (Point - HullPos).GetRotated(-HullYawDeg);
	const float QX = FMath::Abs(Local.X) - ARTSVehicleLabVehicle::HullHalfLength;
	const float QY = FMath::Abs(Local.Y) - ARTSVehicleLabVehicle::HullHalfWidth;
	const float OutX = FMath::Max(QX, 0.0f);
	const float OutY = FMath::Max(QY, 0.0f);
	const float Outside = FMath::Sqrt(OutX * OutX + OutY * OutY);
	const float Inside = FMath::Min(FMath::Max(QX, QY), 0.0f);
	return Outside + Inside - InfantryRadius;
}

void ARTSVehicleLabGameMode::SanitizeSquadGoals(FVector2D Goals[3], const FVector2D& HullPos, float HullYawDeg) const
{
	const float GoalLimit = ARTSVehicleLabVehicle::BoundsHalfExtent - 170.0f;
	const float GoalRadius = InfantryRadius + 36.0f;
	const float GoalSeparation = SquadMinSeparation + 6.0f;
	for (int32 Pass = 0; Pass < 3; ++Pass)
	{
		for (int32 i = 0; i < 3; ++i)
		{
			Goals[i].X = FMath::Clamp(Goals[i].X, -GoalLimit, GoalLimit);
			Goals[i].Y = FMath::Clamp(Goals[i].Y, -GoalLimit, GoalLimit);
			Goals[i] = ResolvePointOutsideHullRadius(Goals[i], HullPos, HullYawDeg, GoalRadius);
		}
		for (int32 A = 0; A < 3; ++A)
		{
			for (int32 B = A + 1; B < 3; ++B)
			{
				const FVector2D Delta = Goals[B] - Goals[A];
				const float D = Delta.Size();
				if (D < GoalSeparation)
				{
					const FVector2D N = D > 0.01f ? Delta / D : FVector2D(1.0f, 0.0f);
					const float Push = (GoalSeparation - D) * 0.5f;
					Goals[A] -= N * Push;
					Goals[B] += N * Push;
				}
			}
		}
	}
	for (int32 i = 0; i < 3; ++i)
	{
		Goals[i].X = FMath::Clamp(Goals[i].X, -GoalLimit, GoalLimit);
		Goals[i].Y = FMath::Clamp(Goals[i].Y, -GoalLimit, GoalLimit);
		Goals[i] = ResolvePointOutsideHullRadius(Goals[i], HullPos, HullYawDeg, GoalRadius);
	}
}

void ARTSVehicleLabGameMode::ConstrainSquadAgainstHull(const FVector2D& HullPos, float HullYawDeg, float WorldLimit)
{
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberPos[i].X = FMath::Clamp(SquadMemberPos[i].X, -WorldLimit, WorldLimit);
		SquadMemberPos[i].Y = FMath::Clamp(SquadMemberPos[i].Y, -WorldLimit, WorldLimit);
		SquadMemberPos[i] = ResolvePointOutsideHull(SquadMemberPos[i], HullPos, HullYawDeg);
	}
	for (int32 Pass = 0; Pass < 3; ++Pass)
	{
		bool bAdjusted = false;
		for (int32 A = 0; A < 3; ++A)
		{
			for (int32 B = A + 1; B < 3; ++B)
			{
				const FVector2D Delta = SquadMemberPos[B] - SquadMemberPos[A];
				const float D = Delta.Size();
				if (D < SquadMinSeparation)
				{
					bAdjusted = true;
					const FVector2D N = D > 0.01f ? Delta / D : FVector2D(1.0f, 0.0f);
					const float Push = (SquadMinSeparation - D) * 0.5f;
					SquadMemberPos[A] -= N * Push;
					SquadMemberPos[B] += N * Push;
					SquadMemberPos[A].X = FMath::Clamp(SquadMemberPos[A].X, -WorldLimit, WorldLimit);
					SquadMemberPos[A].Y = FMath::Clamp(SquadMemberPos[A].Y, -WorldLimit, WorldLimit);
					SquadMemberPos[A] = ResolvePointOutsideHull(SquadMemberPos[A], HullPos, HullYawDeg);
					SquadMemberPos[B].X = FMath::Clamp(SquadMemberPos[B].X, -WorldLimit, WorldLimit);
					SquadMemberPos[B].Y = FMath::Clamp(SquadMemberPos[B].Y, -WorldLimit, WorldLimit);
					SquadMemberPos[B] = ResolvePointOutsideHull(SquadMemberPos[B], HullPos, HullYawDeg);
				}
			}
		}
		if (!bAdjusted)
		{
			break;
		}
	}
	// Hull overlap is never allowed: hard constraint wins over separation/bounds.
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberPos[i].X = FMath::Clamp(SquadMemberPos[i].X, -WorldLimit, WorldLimit);
		SquadMemberPos[i].Y = FMath::Clamp(SquadMemberPos[i].Y, -WorldLimit, WorldLimit);
		SquadMemberPos[i] = ResolvePointOutsideHull(SquadMemberPos[i], HullPos, HullYawDeg);
	}
}

void ARTSVehicleLabGameMode::RecordSquadMetrics(const FVector2D& HullPos, float HullYawDeg, FP8YieldStats* Stats) const
{
	if (!Stats || !Stats->bActive)
	{
		return;
	}
	Stats->bHasMeasure = true;
	int32 Penetrations = 0;
	for (int32 i = 0; i < 3; ++i)
	{
		const float Clear = SignedClearanceToHull(SquadMemberPos[i], HullPos, HullYawDeg);
		Stats->MinClearance = FMath::Min(Stats->MinClearance, Clear);
		if (Clear < -0.25f)
		{
			++Penetrations;
		}
	}
	Stats->PenetrationCount += Penetrations;
	for (int32 A = 0; A < 3; ++A)
	{
		for (int32 B = A + 1; B < 3; ++B)
		{
			Stats->MinSpacing = FMath::Min(Stats->MinSpacing, (SquadMemberPos[B] - SquadMemberPos[A]).Size());
		}
	}
}

void ARTSVehicleLabGameMode::EndVehicleYieldSession(bool bReached, const FVector2D& Pos)
{
	if (!VehicleYieldStats.bActive)
	{
		return;
	}
	VehicleYieldStats.bActive = false;
	if (!VehicleYieldStats.bHasMeasure)
	{
		return;
	}
	int32 YieldedCount = 0;
	for (int32 i = 0; i < 3; ++i)
	{
		if ((VehicleYieldStats.YieldedMask & (1 << i)) != 0)
		{
			++YieldedCount;
		}
	}
	const double Elapsed = (GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0) - VehicleYieldStats.StartTime;
	const float MinClear = VehicleYieldStats.MinClearance >= 99999.0f ? 0.0f : VehicleYieldStats.MinClearance;
	const float MinSpace = VehicleYieldStats.MinSpacing >= 99999.0f ? 0.0f : VehicleYieldStats.MinSpacing;
	LogP8(FString::Printf(TEXT("[P8Yield] 汇总 事件=车辆行驶 避让人数=%d 车辆到达=%s 终点=(%.0f, %.0f) 耗时=%.2fs 硬约束后最小净距=%.1f 穿入数=%d 队友最小间距=%.1f"),
		YieldedCount, bReached ? TEXT("是") : TEXT("否"), Pos.X, Pos.Y, Elapsed, MinClear, VehicleYieldStats.PenetrationCount, MinSpace),
		FLinearColor(0.55f, 1.0f, 0.45f));
}

void ARTSVehicleLabGameMode::ResetVehicleYieldSession()
{
	VehicleYieldStats.Reset();
}

void ARTSVehicleLabGameMode::EndSquadMoveYieldSession(const FVector2D& Center, bool bArrived)
{
	if (!SquadMoveYieldStats.bActive)
	{
		return;
	}
	SquadMoveYieldStats.bActive = false;
	int32 YieldedCount = 0;
	for (int32 i = 0; i < 3; ++i)
	{
		if ((SquadMoveYieldStats.YieldedMask & (1 << i)) != 0)
		{
			++YieldedCount;
		}
	}
	const double Elapsed = (GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0) - SquadMoveYieldStats.StartTime;
	const float MinClear = SquadMoveYieldStats.MinClearance >= 99999.0f ? 0.0f : SquadMoveYieldStats.MinClearance;
	const float MinSpace = SquadMoveYieldStats.MinSpacing >= 99999.0f ? 0.0f : SquadMoveYieldStats.MinSpacing;
	LogP8(FString::Printf(TEXT("[P8Yield] 汇总 事件=小队移动 指令=%s 绕车=%s 到达=%s 中心=(%.0f, %.0f) 耗时=%.2fs 避让人数=%d 硬约束后最小净距=%.1f 穿入数=%d 队友最小间距=%.1f 重规划=%d 路径失败=%d ORCA执行=%d 改速=%d 不可行=%d"),
		*SquadMoveLabel, bSquadDetourUsed ? TEXT("是") : TEXT("否"), bArrived ? TEXT("是") : TEXT("否"),
		Center.X, Center.Y, Elapsed, YieldedCount, MinClear, SquadMoveYieldStats.PenetrationCount, MinSpace,
		SquadReplanCount, SquadPathFailCount, SquadOrcaCalls, SquadOrcaChanged, SquadOrcaInfeasible),
		FLinearColor(0.45f, 0.80f, 1.0f));
	SquadMoveYieldStats.Reset();
}

void ARTSVehicleLabGameMode::OnVehicleBodyStep(const FVector2D& PrevPos, float PrevYawDeg, const FVector2D& NewPos, float NewYawDeg, float StepDt)
{
	if (!bSquadBuilt || bSquadDestroyed)
	{
		return;
	}
	const FVector2D Move = NewPos - PrevPos;
	const float YawDelta = FMath::Abs(FMath::FindDeltaAngleDegrees(PrevYawDeg, NewYawDeg));
	if (Move.SizeSquared() <= 1e-6f && YawDelta <= 1e-4f)
	{
		return;
	}
	if (!VehicleYieldStats.bActive)
	{
		VehicleYieldStats.Reset();
		VehicleYieldStats.bActive = true;
		VehicleYieldStats.StartTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
		VehicleYieldStats.StartPos = PrevPos;
	}
	const bool bTeleport = Move.Size() > 200.0f || YawDelta > 30.0f;
	const float WorldLimit = ARTSVehicleLabVehicle::BoundsHalfExtent - 170.0f;
	const float L = ARTSVehicleLabVehicle::HullHalfLength;
	const float W = ARTSVehicleLabVehicle::HullHalfWidth;
	const float FrontExtent = L + InfantryRadius;
	const float SideClearTarget = W + InfantryRadius + 8.0f;
	const float VehicleSpeed = Vehicle ? Vehicle->GetSpeed() : 0.0f;
	const float Lookahead = bTeleport ? 0.0f : (Move.Size() + 60.0f + FMath::Clamp(VehicleSpeed, 0.0f, 700.0f) * 0.35f);
	const float StepAmtMax = YieldSpeed * FMath::Max(StepDt, 0.0f);
	const float YawRad = FMath::DegreesToRadians(NewYawDeg);
	const FVector2D Right(-FMath::Sin(YawRad), FMath::Cos(YawRad));

	for (int32 i = 0; i < 3; ++i)
	{
		const FVector2D PosBefore = SquadMemberPos[i];
		const float ClearBefore = SignedClearanceToHull(PosBefore, NewPos, NewYawDeg);
		FVector2D Local = (PosBefore - NewPos).GetRotated(-NewYawDeg);
		if (SquadYieldSide[i] == 0 || (ClearBefore > 260.0f && FMath::Abs(Local.Y) > 8.0f))
		{
			if (FMath::Abs(Local.Y) > 8.0f)
			{
				SquadYieldSide[i] = Local.Y > 0.0f ? 1 : -1;
			}
			else if (SquadYieldSide[i] == 0)
			{
				int32 LeftCount = 0;
				int32 RightCount = 0;
				for (int32 j = 0; j < 3; ++j)
				{
					if (j == i)
					{
						continue;
					}
					if (SquadYieldSide[j] < 0)
					{
						++LeftCount;
					}
					else if (SquadYieldSide[j] > 0)
					{
						++RightCount;
					}
				}
				SquadYieldSide[i] = (RightCount <= LeftCount) ? 1 : -1;
			}
		}
		const int32 Side = SquadYieldSide[i] >= 0 ? 1 : -1;
		bool bYielded = false;
		if (!bTeleport)
		{
			Local = (PosBefore - NewPos).GetRotated(-NewYawDeg);
			const bool bInFrontCorridor = Local.X > -(L * 0.3f) && Local.X < FrontExtent + Lookahead;
			const float Needed = SideClearTarget - FMath::Abs(Local.Y);
			const bool bRotationThreat = YawDelta > 1e-4f && ClearBefore < 45.0f;
			if (Needed > 0.0f && (bInFrontCorridor || bRotationThreat) && StepAmtMax > 0.0f)
			{
				const float StepAmt = FMath::Min(StepAmtMax, Needed);
				FVector2D Candidate = PosBefore + Right * (Side * StepAmt);
				Candidate.X = FMath::Clamp(Candidate.X, -WorldLimit, WorldLimit);
				Candidate.Y = FMath::Clamp(Candidate.Y, -WorldLimit, WorldLimit);
				Candidate = ResolvePointOutsideHull(Candidate, NewPos, NewYawDeg);
				if ((Candidate - PosBefore).SizeSquared() > 1e-4f)
				{
					SquadMemberPos[i] = Candidate;
					bYielded = true;
				}
			}
		}
		const FVector2D Resolved = ResolvePointOutsideHull(SquadMemberPos[i], NewPos, NewYawDeg);
		if ((Resolved - SquadMemberPos[i]).SizeSquared() > 0.01f)
		{
			SquadMemberPos[i] = Resolved;
			bYielded = true;
		}
		if (bYielded)
		{
			VehicleYieldStats.YieldedMask |= (1 << i);
		}
	}
	ConstrainSquadAgainstHull(NewPos, NewYawDeg, WorldLimit);
	RecordSquadMetrics(NewPos, NewYawDeg, &VehicleYieldStats);
	RecordSquadMetrics(NewPos, NewYawDeg, &SquadMoveYieldStats);
}

FVector2D ARTSVehicleLabGameMode::TestSlotWorld(int32 SlotIndex, int32 MemberIndex) const
{
	const FVector2D* Slots = SquadFrontSlots;
	if (SlotIndex == 1)
	{
		Slots = SquadSideSlots;
	}
	else if (SlotIndex == 2)
	{
		Slots = SquadRearSlots;
	}
	const FVector2D Local = Slots[FMath::Clamp(MemberIndex, 0, 2)];
	if (!Vehicle)
	{
		return Local;
	}
	return Vehicle->GetBodyLocation2D() + Local.GetRotated(Vehicle->GetBodyYaw());
}

float ARTSVehicleLabGameMode::TestSlotYaw(int32 SlotIndex) const
{
	const float HullYaw = Vehicle ? Vehicle->GetBodyYaw() : 0.0f;
	if (SlotIndex == 0)
	{
		return FMath::UnwindDegrees(HullYaw + 180.0f);
	}
	if (SlotIndex == 1)
	{
		return FMath::UnwindDegrees(HullYaw + 270.0f);
	}
	return FMath::UnwindDegrees(HullYaw);
}

void ARTSVehicleLabGameMode::ToggleSelection()
{
	bSquadSelected = !bSquadSelected;
	const TCHAR* Label = GetSelectedSideLabel();
	SetNote(FString::Printf(TEXT("当前选中：%s"), Label));
	LogP8(FString::Printf(TEXT("[P8Lab] 选队 当前=%s"), Label),
		bSquadSelected ? FLinearColor(0.45f, 0.75f, 1.0f) : FLinearColor(1.0f, 0.65f, 0.25f));
}

void ARTSVehicleLabGameMode::RequestFireSelected()
{
	if (!bSquadSelected)
	{
		if (!Vehicle)
		{
			return;
		}
		if (bVehicleDestroyed)
		{
			SetNote(TEXT("装甲车已瘫痪，按 R 重置双方"));
			return;
		}
		if (bSquadDestroyed)
		{
			SetNote(TEXT("小队已瘫痪，按 R 重置双方"));
			return;
		}
		if (VehicleCooldown > 0.01f)
		{
			SetNote(FString::Printf(TEXT("装甲车冷却中 %.1fs"), VehicleCooldown));
			return;
		}
		Vehicle->IssueFireOrder(GetSquadCenter2D());
		SetNote(TEXT("装甲车：炮塔转向小队，对准后自动开火"));
		return;
	}

	if (bSquadDestroyed)
	{
		SetNote(TEXT("小队已瘫痪，按 R 重置双方"));
		return;
	}
	if (bVehicleDestroyed)
	{
		SetNote(TEXT("装甲车已瘫痪，按 R 重置双方"));
		return;
	}
	if (SquadCooldown > 0.01f)
	{
		SetNote(FString::Printf(TEXT("小队冷却中 %.1fs"), SquadCooldown));
		return;
	}
	FireSquadAtVehicle();
}

void ARTSVehicleLabGameMode::CancelSelected()
{
	if (!bSquadSelected)
	{
		if (Vehicle)
		{
			const bool bHadOrder = Vehicle->HasFireOrder();
			Vehicle->ClearFireOrder();
			Vehicle->StopVehicle();
			SetNote(bHadOrder ? TEXT("装甲车：取消射击指令并停车") : TEXT("装甲车：停车"));
		}
		return;
	}
	if (bSquadMoving)
	{
		bSquadMoving = false;
		bSquadHasMoveOrder = false;
		bSquadArrived = false;
		for (int32 i = 0; i < 3; ++i)
		{
			SquadMemberGoal[i] = SquadMemberPos[i];
			SquadMemberPath[i].Reset();
			SquadMemberWaypoint[i] = 0;
			SquadMemberVel[i] = FVector2D::ZeroVector;
			bSquadMemberNoPath[i] = false;
		}
		LogP8(FString::Printf(TEXT("[P8Path] 结束 指令=%s 到达=否 原因=取消 重规划=%d 路径失败=%d ORCA执行=%d 改速=%d 不可行=%d"),
			*SquadMoveLabel, SquadReplanCount, SquadPathFailCount, SquadOrcaCalls, SquadOrcaChanged, SquadOrcaInfeasible), FLinearColor(1.0f, 0.85f, 0.35f));
		EndSquadMoveYieldSession(GetSquadCenter2D(), false);
		SetNote(TEXT("小队：取消移动"));
	}
	else
	{
		SetNote(TEXT("小队：无移动可取消"));
	}
}

void ARTSVehicleLabGameMode::StartSquadMove(const FVector2D Goals[3], const FVector2D& Center, float YawDeg, const FString& Label)
{
	FVector2D Sanitized[3] = { Goals[0], Goals[1], Goals[2] };
	if (Vehicle)
	{
		SanitizeSquadGoals(Sanitized, Vehicle->GetBodyLocation2D(), Vehicle->GetBodyYaw());
	}
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberGoal[i] = Sanitized[i];
	}
	SquadMoveCenter = Center;
	SquadYawDeg = FMath::UnwindDegrees(YawDeg);
	SquadMoveLabel = Label;
	SquadMoveYieldStats.Reset();
	SquadMoveYieldStats.bActive = true;
	SquadMoveYieldStats.StartTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	SquadMoveYieldStats.StartPos = GetSquadCenter2D();
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberPath[i].Reset();
		SquadMemberWaypoint[i] = 0;
		SquadMemberVel[i] = FVector2D::ZeroVector;
		SquadMemberLastHullPos[i] = FVector2D::ZeroVector;
		SquadMemberLastHullYaw[i] = 0.0f;
		SquadMemberReplanCooldown[i] = 0.0f;
		SquadMemberValidateTimer[i] = 0.0f;
		SquadMemberStallSeconds[i] = 0.0f;
		bSquadMemberNoPath[i] = false;
	}
	bSquadDetourUsed = false;
	SquadReplanCount = 0;
	SquadPathFailCount = 0;
	SquadOrcaCalls = 0;
	SquadOrcaChanged = 0;
	SquadOrcaInfeasible = 0;
	SquadOrcaUnchanged = 0;
	SquadOrcaMaxDelta = 0.0f;
	bSquadHasMoveOrder = true;
	bSquadMoving = true;
	bSquadArrived = false;
	SquadMoveStartTime = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0;
	for (int32 i = 0; i < 3; ++i)
	{
		PlanSquadMemberPath(i, TEXT("下令"), false);
	}
	const bool bAnyPath = !bSquadMemberNoPath[0] || !bSquadMemberNoPath[1] || !bSquadMemberNoPath[2];
	if (!bAnyPath)
	{
		bSquadMoving = false;
		bSquadHasMoveOrder = false;
		bSquadArrived = false;
		LogP8(FString::Printf(TEXT("[P8Path] 失败 指令=%s 原因=全部无路 重规划=%d 路径失败=%d"),
			*SquadMoveLabel, SquadReplanCount, SquadPathFailCount), FLinearColor(1.0f, 0.35f, 0.30f));
		EndSquadMoveYieldSession(GetSquadCenter2D(), false);
		SetNote(FString::Printf(TEXT("小队无路：%s"), *SquadMoveLabel));
		return;
	}
	SetNote(FString::Printf(TEXT("小队移动→%s"), *Label));
}

void ARTSVehicleLabGameMode::OrderSquadToTestPosition(int32 SlotIndex)
{
	if (SlotIndex < 0 || SlotIndex > 2)
	{
		return;
	}
	if (bSquadDestroyed)
	{
		SetNote(TEXT("小队已瘫痪，按 R 重置双方"));
		return;
	}
	if (!Vehicle)
	{
		return;
	}
	FVector2D Goals[3];
	for (int32 i = 0; i < 3; ++i)
	{
		Goals[i] = TestSlotWorld(SlotIndex, i);
	}
	const float Yaw = TestSlotYaw(SlotIndex);
	const TCHAR* Label = (SlotIndex == 0) ? TEXT("正面测试位") : ((SlotIndex == 1) ? TEXT("侧面测试位(右)") : TEXT("后部测试位"));
	const FVector2D Center = (Goals[0] + Goals[1] + Goals[2]) / 3.0f;
	StartSquadMove(Goals, Center, Yaw, Label);
	LogP8(FString::Printf(TEXT("[P8Lab] 小队移动 指令=%s 中心=(%.0f, %.0f) 朝向=%.1f° 车体世界角=%.1f 炮塔世界角=%.1f"),
		Label, Center.X, Center.Y, FMath::UnwindDegrees(Yaw), Vehicle->GetBodyYaw(), Vehicle->GetTurretYaw()),
		FLinearColor(0.35f, 0.65f, 1.0f));
}

void ARTSVehicleLabGameMode::OrderSquadMoveTo(const FVector2D& Point, bool bFromUser)
{
	if (bSquadDestroyed)
	{
		SetNote(TEXT("小队已瘫痪，按 R 重置双方"));
		return;
	}
	if (!Vehicle)
	{
		return;
	}
	const float Limit = ARTSVehicleLabVehicle::BoundsHalfExtent - 150.0f;
	FVector2D Target(FMath::Clamp(Point.X, -Limit, Limit), FMath::Clamp(Point.Y, -Limit, Limit));
	const FVector2D HullPos = Vehicle->GetBodyLocation2D();
	const float HullYaw = Vehicle->GetBodyYaw();

	// Keep the formation center clear of the hull so slots can be formed without interpenetration.
	FVector2D CenterLocal = (Target - HullPos).GetRotated(-HullYaw);
	const float ExcludeX = ARTSVehicleLabVehicle::HullHalfLength + 110.0f;
	const float ExcludeY = ARTSVehicleLabVehicle::HullHalfWidth + 170.0f;
	if (FMath::Abs(CenterLocal.X) < ExcludeX && FMath::Abs(CenterLocal.Y) < ExcludeY)
	{
		const float PushX = ExcludeX - FMath::Abs(CenterLocal.X);
		const float PushY = ExcludeY - FMath::Abs(CenterLocal.Y);
		if (PushX <= PushY)
		{
			CenterLocal.X = (CenterLocal.X >= 0.0f ? 1.0f : -1.0f) * ExcludeX;
		}
		else
		{
			CenterLocal.Y = (CenterLocal.Y >= 0.0f ? 1.0f : -1.0f) * ExcludeY;
		}
		Target = HullPos + CenterLocal.GetRotated(HullYaw);
		Target.X = FMath::Clamp(Target.X, -Limit, Limit);
		Target.Y = FMath::Clamp(Target.Y, -Limit, Limit);
	}

	const FVector2D CurrentCenter = GetSquadCenter2D();
	FVector2D Dir = Target - CurrentCenter;
	const float DirLen = Dir.Size();
	FVector2D Forward;
	if (DirLen > 4.0f)
	{
		Forward = Dir / DirLen;
	}
	else
	{
		const float YawRad = FMath::DegreesToRadians(SquadYawDeg);
		Forward = FVector2D(FMath::Cos(YawRad), FMath::Sin(YawRad));
	}
	const FVector2D Lateral(-Forward.Y, Forward.X);
	FVector2D Goals[3];
	for (int32 i = 0; i < 3; ++i)
	{
		const float Offset = (i - 1) * SquadSlotSpacing;
		FVector2D Goal = Target + Lateral * Offset;
		Goal.X = FMath::Clamp(Goal.X, -Limit + 30.0f, Limit - 30.0f);
		Goal.Y = FMath::Clamp(Goal.Y, -Limit + 30.0f, Limit - 30.0f);
		// Goals inside or hugging the hull are remapped to a reachable external station in StartSquadMove.
		Goals[i] = Goal;
	}
	const float MoveYaw = FMath::RadiansToDegrees(FMath::Atan2(Forward.Y, Forward.X));
	StartSquadMove(Goals, Target, MoveYaw, TEXT("右键目标"));
	LogP8(FString::Printf(TEXT("[P8Lab] 小队移动 指令=右键 中心=(%.0f, %.0f) 朝向=%.1f°"),
		Target.X, Target.Y, FMath::UnwindDegrees(MoveYaw)), FLinearColor(0.35f, 0.65f, 1.0f));
	(void)bFromUser;
}

void ARTSVehicleLabGameMode::PlanSquadMemberPath(int32 MemberIndex, const FString& Reason, bool bReplan)
{
	UWorld* World = GetWorld();
	if (!World || MemberIndex < 0 || MemberIndex > 2)
	{
		return;
	}
	const FVector2D HullPos = Vehicle ? Vehicle->GetBodyLocation2D() : FVector2D::ZeroVector;
	const float HullYaw = Vehicle ? Vehicle->GetBodyYaw() : 0.0f;
	const FVector2D Pos = SquadMemberPos[MemberIndex];
	const FVector2D Goal = SquadMemberGoal[MemberIndex];
	const FRTSFormationQuery Query = MakeSquadPlannerQuery(HullPos, HullYaw);
	TArray<FVector> NewPath;
	FRTSFormationPathStats Stats;
	const bool bFound = FRTSFormationPlanner::FindPath(*World, FVector(Pos.X, Pos.Y, SquadFeetZ), FVector(Goal.X, Goal.Y, SquadFeetZ), NewPath, Query, &Stats);
	if (bReplan)
	{
		++SquadReplanCount;
	}
	if (bFound && !NewPath.IsEmpty())
	{
		SquadMemberPath[MemberIndex] = MoveTemp(NewPath);
		SquadMemberWaypoint[MemberIndex] = 0;
		bSquadMemberNoPath[MemberIndex] = false;
		SquadMemberLastHullPos[MemberIndex] = HullPos;
		SquadMemberLastHullYaw[MemberIndex] = HullYaw;
		SquadMemberValidateTimer[MemberIndex] = 0.0f;
		if (Stats.bUsedAStar)
		{
			bSquadDetourUsed = true;
		}
		LogP8(FString::Printf(TEXT("[P8Path] %s 指令=%s 成员=#%d 原因=%s 方式=%s 节点=%d 路点=%d 起点=(%.0f, %.0f) 目标=(%.0f, %.0f) 车体=(%.0f, %.0f) 车角=%.1f 重规划次数=%d"),
			bReplan ? TEXT("重规划") : TEXT("下令"), *SquadMoveLabel, MemberIndex, *Reason,
			Stats.bUsedAStar ? TEXT("A*") : TEXT("直接"), Stats.ExpandedNodes, SquadMemberPath[MemberIndex].Num(),
			Pos.X, Pos.Y, Goal.X, Goal.Y, HullPos.X, HullPos.Y, HullYaw, SquadReplanCount),
			Stats.bUsedAStar ? FLinearColor(1.0f, 0.75f, 0.25f) : FLinearColor(0.55f, 1.0f, 0.45f));
	}
	else
	{
		SquadMemberPath[MemberIndex].Reset();
		SquadMemberWaypoint[MemberIndex] = 0;
		bSquadMemberNoPath[MemberIndex] = true;
		++SquadPathFailCount;
		LogP8(FString::Printf(TEXT("[P8Path] %s失败 指令=%s 成员=#%d 原因=%s 方式=无路 节点=%d 路点=0 起点=(%.0f, %.0f) 目标=(%.0f, %.0f) 车体=(%.0f, %.0f) 车角=%.1f 重规划次数=%d"),
			bReplan ? TEXT("重规划") : TEXT("下令"), *SquadMoveLabel, MemberIndex, *Reason, Stats.ExpandedNodes,
			Pos.X, Pos.Y, Goal.X, Goal.Y, HullPos.X, HullPos.Y, HullYaw, SquadReplanCount),
			FLinearColor(1.0f, 0.35f, 0.30f));
	}
}

void ARTSVehicleLabGameMode::TickSquadMovement(float DeltaSeconds)
{
	if (!bSquadBuilt || bSquadDestroyed)
	{
		UpdateSquadVisuals();
		return;
	}
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	const FVector2D HullPos = Vehicle ? Vehicle->GetBodyLocation2D() : FVector2D::ZeroVector;
	const float HullYaw = Vehicle ? Vehicle->GetBodyYaw() : 0.0f;
	const float WorldLimit = ARTSVehicleLabVehicle::BoundsHalfExtent - 170.0f;

	// Small substeps (<= 1/60 s): active soldier movement and the wall constraint advance together.
	const float ClampedDelta = FMath::Clamp(DeltaSeconds, 0.0f, 4.0f);
	const float MaxSubstep = 1.0f / 60.0f;
	const int32 NumSubsteps = FMath::Clamp(FMath::CeilToInt(ClampedDelta / MaxSubstep), 1, 240);
	const float StepDt = ClampedDelta / static_cast<float>(NumSubsteps);

	for (int32 StepIndex = 0; StepIndex < NumSubsteps; ++StepIndex)
	{
		FVector2D SnapPos[3];
		for (int32 i = 0; i < 3; ++i)
		{
			SnapPos[i] = SquadMemberPos[i];
		}
		if (bSquadMoving && StepDt > 0.0f)
		{
			// Same-substep-start snapshot is used for every soldier's ORCA neighbour list; vehicle is never a neighbour.
			const FRTSFormationQuery Query = MakeSquadPlannerQuery(HullPos, HullYaw);
			for (int32 i = 0; i < 3; ++i)
			{
				SquadMemberReplanCooldown[i] = FMath::Max(0.0f, SquadMemberReplanCooldown[i] - StepDt);
				SquadMemberValidateTimer[i] = FMath::Max(0.0f, SquadMemberValidateTimer[i] - StepDt);
				if (bSquadMemberNoPath[i])
				{
					SquadMemberVel[i] = FVector2D::ZeroVector;
					SquadMemberStallSeconds[i] += StepDt;
					if (SquadMemberReplanCooldown[i] <= 0.0f)
					{
						SquadMemberReplanCooldown[i] = SquadPathReplanInterval;
						PlanSquadMemberPath(i, TEXT("无路重试"), true);
					}
					continue;
				}
				TArray<FVector>& Path = SquadMemberPath[i];
				if (Path.IsEmpty())
				{
					SquadMemberVel[i] = FVector2D::ZeroVector;
					continue;
				}
				const FVector2D Pos = SquadMemberPos[i];
				while (SquadMemberWaypoint[i] < Path.Num())
				{
					const float Accept = (SquadMemberWaypoint[i] == Path.Num() - 1) ? SquadArriveRadius : SquadPathWaypointRadius;
					if (FVector2D::DistSquared(Pos, FVector2D(Path[SquadMemberWaypoint[i]].X, Path[SquadMemberWaypoint[i]].Y)) <= FMath::Square(Accept))
					{
						++SquadMemberWaypoint[i];
					}
					else
					{
						break;
					}
				}
				if (SquadMemberWaypoint[i] >= Path.Num())
				{
					SquadMemberVel[i] = FVector2D::ZeroVector;
					continue;
				}
				// Hull moved: re-check the current segment with CanStep using the current hull pose, throttled.
				if (SquadMemberValidateTimer[i] <= 0.0f)
				{
					const double HullMovedSq = FVector2D::DistSquared(HullPos, SquadMemberLastHullPos[i]);
					const float HullTurned = FMath::Abs(FMath::FindDeltaAngleDegrees(SquadMemberLastHullYaw[i], HullYaw));
					if (HullMovedSq > 4.0 || HullTurned > 0.5f)
					{
						SquadMemberValidateTimer[i] = 0.05f;
						SquadMemberLastHullPos[i] = HullPos;
						SquadMemberLastHullYaw[i] = HullYaw;
						const FVector& Waypoint = Path[SquadMemberWaypoint[i]];
						const FVector FromFeet(Pos.X, Pos.Y, SquadFeetZ);
						const FVector ToFeet(Waypoint.X, Waypoint.Y, SquadFeetZ);
						if (!FRTSFormationPlanner::CanStep(*World, FromFeet, ToFeet, Query))
						{
							if (SquadMemberReplanCooldown[i] <= 0.0f)
							{
								SquadMemberReplanCooldown[i] = SquadPathReplanInterval;
								PlanSquadMemberPath(i, TEXT("CanStep失效"), true);
							}
							SquadMemberVel[i] = FVector2D::ZeroVector;
							SquadMemberStallSeconds[i] += StepDt;
							continue;
						}
					}
				}
				const FVector& Waypoint = Path[SquadMemberWaypoint[i]];
				const FVector2D Target2D(Waypoint.X, Waypoint.Y);
				const FVector2D ToWay = Target2D - Pos;
				const float DistToWay = ToWay.Size();
				if (DistToWay < 1e-3f)
				{
					SquadMemberVel[i] = FVector2D::ZeroVector;
					continue;
				}
				const FVector2D PrefDir = ToWay / DistToWay;
				const FVector2D PrefVel = PrefDir * SquadSpeed;
				// Near the final goal, bypass ORCA so the last step cannot deadlock against squadmates.
				const bool bNearGoal = (SquadMemberWaypoint[i] == Path.Num() - 1) && DistToWay <= SquadOrcaGoalBypassRadius;
				FVector2D NewVel = PrefVel;
				if (!bNearGoal)
				{
					FRTSSquadOrcaRequest Request;
					Request.Position = FVector(SnapPos[i].X, SnapPos[i].Y, 0.0);
					Request.PreferredVelocity = FVector(PrefVel.X, PrefVel.Y, 0.0);
					Request.DeltaSeconds = FMath::Max(static_cast<double>(StepDt), 1e-4);
					Request.Radius = InfantryRadius;
					Request.TimeHorizon = 1.0;
					Request.Neighbors.Reserve(2);
					for (int32 j = 0; j < 3; ++j)
					{
						if (j == i)
						{
							continue;
						}
						FRTSSquadOrcaNeighbor& Neighbor = Request.Neighbors.AddDefaulted_GetRef();
						Neighbor.Position = FVector(SnapPos[j].X, SnapPos[j].Y, 0.0);
						Neighbor.Velocity = FVector(SquadMemberVel[j].X, SquadMemberVel[j].Y, 0.0);
						Neighbor.Responsibility = 0.5;
					}
					const FRTSSquadOrcaResult Result = URTSSquadMovementSubsystem::SolveOrcaStep(World, Request);
					if (Result.bExecuted)
					{
						++SquadOrcaCalls;
						if (Result.Status == ERTSSquadOrcaStatus::FeasibleChanged)
						{
							++SquadOrcaChanged;
							SquadOrcaMaxDelta = FMath::Max(SquadOrcaMaxDelta, static_cast<float>((FVector2D(Result.Velocity.X, Result.Velocity.Y) - PrefVel).Size()));
						}
						else if (Result.Status == ERTSSquadOrcaStatus::Infeasible)
						{
							++SquadOrcaInfeasible;
						}
						else
						{
							++SquadOrcaUnchanged;
						}
						NewVel = FVector2D(Result.Velocity.X, Result.Velocity.Y);
					}
				}
				FVector2D Delta = NewVel * StepDt;
				const double MaxAdvance = FMath::Min(static_cast<double>(SquadSpeed) * StepDt, static_cast<double>(DistToWay));
				const double DeltaLen = Delta.Size();
				if (DeltaLen > MaxAdvance && DeltaLen > 1e-6)
				{
					Delta *= MaxAdvance / DeltaLen;
				}
				FVector2D NewPos = Pos + Delta;
				NewPos.X = FMath::Clamp(NewPos.X, -WorldLimit, WorldLimit);
				NewPos.Y = FMath::Clamp(NewPos.Y, -WorldLimit, WorldLimit);
				SquadMemberPos[i] = ResolvePointOutsideHull(NewPos, HullPos, HullYaw);
			}
		}

		ConstrainSquadAgainstHull(HullPos, HullYaw, WorldLimit);
		RecordSquadMetrics(HullPos, HullYaw, &SquadMoveYieldStats);
		RecordSquadMetrics(HullPos, HullYaw, &VehicleYieldStats);

		if (bSquadMoving && StepDt > 0.0f)
		{
			for (int32 i = 0; i < 3; ++i)
			{
				SquadMemberVel[i] = (SquadMemberPos[i] - SnapPos[i]) / StepDt;
			}
			bool bStallFailure = false;
			int32 FailedMember = 0;
			for (int32 i = 0; i < 3; ++i)
			{
				if (!bSquadMemberNoPath[i] && SquadMemberWaypoint[i] >= SquadMemberPath[i].Num())
				{
					SquadMemberStallSeconds[i] = 0.0f;
					continue;
				}
				const double Moved = (SquadMemberPos[i] - SnapPos[i]).Size();
				if (Moved < FMath::Max(0.02, 0.15 * static_cast<double>(SquadSpeed) * StepDt))
				{
					SquadMemberStallSeconds[i] += StepDt;
				}
				else
				{
					SquadMemberStallSeconds[i] = 0.0f;
				}
				if (SquadMemberStallSeconds[i] >= SquadPathMaxStallSeconds)
				{
					bStallFailure = true;
					FailedMember = i;
					break;
				}
				if (SquadMemberStallSeconds[i] >= SquadPathReplanStallSeconds && SquadMemberReplanCooldown[i] <= 0.0f && !bSquadMemberNoPath[i])
				{
					SquadMemberReplanCooldown[i] = SquadPathReplanInterval;
					PlanSquadMemberPath(i, TEXT("停滞"), true);
				}
			}
			if (bStallFailure)
			{
				bSquadMoving = false;
				bSquadHasMoveOrder = false;
				bSquadArrived = false;
				for (int32 i = 0; i < 3; ++i)
				{
					SquadMemberGoal[i] = SquadMemberPos[i];
					SquadMemberPath[i].Reset();
					SquadMemberWaypoint[i] = 0;
					SquadMemberVel[i] = FVector2D::ZeroVector;
				}
				LogP8(FString::Printf(TEXT("[P8Path] 失败 指令=%s 成员=#%d 原因=停滞超时 重规划=%d 路径失败=%d ORCA执行=%d 改速=%d 不可行=%d 最大改速=%.1f"),
					*SquadMoveLabel, FailedMember, SquadReplanCount, SquadPathFailCount, SquadOrcaCalls, SquadOrcaChanged, SquadOrcaInfeasible, SquadOrcaMaxDelta),
					FLinearColor(1.0f, 0.35f, 0.30f));
				SetNote(FString::Printf(TEXT("小队路径失败：%s"), *SquadMoveLabel));
				EndSquadMoveYieldSession(GetSquadCenter2D(), false);
			}
		}

		if (bSquadMoving)
		{
			bool bAllArrived = true;
			for (int32 i = 0; i < 3; ++i)
			{
				if ((SquadMemberGoal[i] - SquadMemberPos[i]).Size() > SquadArriveRadius)
				{
					bAllArrived = false;
					break;
				}
			}
			if (bAllArrived)
			{
				bSquadMoving = false;
				bSquadArrived = true;
				const FVector2D Center = GetSquadCenter2D();
				SquadMoveCenter = Center;
				const float Elapsed = GetWorld() ? GetWorld()->GetTimeSeconds() - SquadMoveStartTime : 0.0f;
				LogP8(FString::Printf(TEXT("[P8Lab] 小队移动到达 中心=(%.0f, %.0f) 朝向=%.1f° 目标=%s 车体世界角=%.1f 炮塔世界角=%.1f 耗时=%.2fs"),
					Center.X, Center.Y, SquadYawDeg, *SquadMoveLabel,
					Vehicle ? Vehicle->GetBodyYaw() : 0.0f, Vehicle ? Vehicle->GetTurretYaw() : 0.0f, Elapsed),
					FLinearColor(0.30f, 0.80f, 1.0f));
				LogP8(FString::Printf(TEXT("[P8Path] 结束 指令=%s 到达=是 重规划=%d 路径失败=%d ORCA执行=%d 改速=%d 未改=%d 不可行=%d 最大改速=%.1f 路点=#0:%d,#1:%d,#2:%d"),
					*SquadMoveLabel, SquadReplanCount, SquadPathFailCount, SquadOrcaCalls, SquadOrcaChanged, SquadOrcaUnchanged, SquadOrcaInfeasible, SquadOrcaMaxDelta,
					SquadMemberPath[0].Num(), SquadMemberPath[1].Num(), SquadMemberPath[2].Num()),
					FLinearColor(0.30f, 0.80f, 1.0f));
				SetNote(FString::Printf(TEXT("小队到达：%s"), *SquadMoveLabel));
				EndSquadMoveYieldSession(Center, true);
			}
		}
	}
	UpdateSquadVisuals();
}

int32 ARTSVehicleLabGameMode::FindSquadMemberNearest(const FVector2D& Point) const
{
	int32 BestIndex = 0;
	float BestDistSq = (SquadMemberPos[0] - Point).SizeSquared();
	for (int32 i = 1; i < 3; ++i)
	{
		const float DistSq = (SquadMemberPos[i] - Point).SizeSquared();
		if (DistSq < BestDistSq)
		{
			BestDistSq = DistSq;
			BestIndex = i;
		}
	}
	return BestIndex;
}

void ARTSVehicleLabGameMode::ShowTracer(UStaticMeshComponent* Tracer, const FVector& Start, const FVector& End, float Duration, bool bFromVehicle)
{
	if (!Tracer)
	{
		return;
	}
	const FVector Delta = End - Start;
	const float Length = Delta.Size();
	if (Length < 1.0f)
	{
		return;
	}
	const FRotator Rot = FRotationMatrix::MakeFromX(Delta / Length).Rotator();
	const FVector Mid = (Start + End) * 0.5f;
	Tracer->SetWorldLocationAndRotation(Mid, Rot);
	const float Thickness = bFromVehicle ? 0.085f : 0.115f;
	Tracer->SetWorldScale3D(FVector(Length / 100.0f, Thickness, Thickness));
	Tracer->SetVisibility(true);
	const float Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0f;
	if (bFromVehicle)
	{
		VehicleTracerUntil = Now + Duration;
	}
	else
	{
		SquadTracerUntil = Now + Duration;
	}
}

void ARTSVehicleLabGameMode::FireVehicleAtSquad()
{
	if (!Vehicle || bVehicleDestroyed || bSquadDestroyed)
	{
		return;
	}
	const float Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0f;
	const FVector Muzzle = Vehicle->GetMuzzleWorldLocation();
	const FVector2D Muzzle2D(Muzzle.X, Muzzle.Y);
	const int32 HitMember = FindSquadMemberNearest(Muzzle2D);
	const FVector2D SquadCenter = GetSquadCenter2D();
	const FP8ArmorOutcome Outcome = EvaluateArmor(SquadCenter, SquadYawDeg, Muzzle2D, false);
	const float BeforeHP = SquadHP;
	if (Outcome.bPenetrated)
	{
		SquadHP = FMath::Max(0.0f, SquadHP - Outcome.Damage);
	}
	const float AfterHP = SquadHP;
	VehicleCooldown = VehicleReloadSeconds;
	Vehicle->ClearFireOrder();

	const FVector End(SquadMemberPos[HitMember].X, SquadMemberPos[HitMember].Y, SquadGroundZ + 100.0f);
	ShowTracer(VehicleTracer, Muzzle, End, 0.24f, true);

	LastCombatText = FString::Printf(TEXT("装甲车→小队 分区=%s 斜角=%.1f° %s 扣血=%.0f | 小队HP %.0f→%.0f"),
		*Outcome.ZoneLabel, Outcome.ObliquityDeg, *Outcome.ResultLabel, Outcome.Damage, BeforeHP, AfterHP);
	LastCombatColor = Outcome.bPenetrated ? FLinearColor(0.35f, 1.0f, 0.55f) : FLinearColor(1.0f, 0.40f, 0.32f);
	LastCombatTime = Now;
	LogP8(FString::Printf(TEXT("[P8Lab] 开火 方=装甲车 目标=小队 成员=#%d 分区=%s 斜角=%.1f° 穿深=%.0f 等效装甲=%.1f 结果=%s 扣血=%.0f 车体世界角=%.1f 炮塔世界角=%.1f 炮塔相对角=%.1f 小队HP=%.0f->%.0f"),
		HitMember, *Outcome.ZoneLabel, Outcome.ObliquityDeg, PenetrationPower, Outcome.EffectiveArmor, *Outcome.ResultLabel, Outcome.Damage,
		Vehicle->GetBodyYaw(), Vehicle->GetTurretYaw(), Vehicle->GetTurretRelativeYaw(), BeforeHP, AfterHP),
		FLinearColor(1.0f, 0.65f, 0.25f));

	if (SquadHP <= 0.0f)
	{
		MarkSquadDestroyed();
	}
}

void ARTSVehicleLabGameMode::FireSquadAtVehicle()
{
	if (!Vehicle || bSquadDestroyed || bVehicleDestroyed)
	{
		return;
	}
	const float Now = GetWorld() ? GetWorld()->GetTimeSeconds() : 0.0f;
	const FVector2D VehiclePos = Vehicle->GetBodyLocation2D();
	const float HullYaw = Vehicle->GetBodyYaw();
	// Use the actual firing member position and hull yaw, not the turret or the slot key.
	const int32 Shooter = FindSquadMemberNearest(VehiclePos);
	const FVector2D ShooterPos = SquadMemberPos[Shooter];
	const FP8ArmorOutcome Outcome = EvaluateArmor(VehiclePos, HullYaw, ShooterPos, true);
	const float BeforeHP = VehicleHP;
	if (Outcome.bPenetrated)
	{
		VehicleHP = FMath::Max(0.0f, VehicleHP - Outcome.Damage);
	}
	const float AfterHP = VehicleHP;
	SquadCooldown = SquadReloadSeconds;

	const FVector2D ToShooter = (ShooterPos - VehiclePos).GetSafeNormal();
	const FVector End(VehiclePos.X + ToShooter.X * 150.0f, VehiclePos.Y + ToShooter.Y * 150.0f, SquadGroundZ + 98.0f);
	const float SquadYawRad = FMath::DegreesToRadians(SquadYawDeg);
	const FVector2D Forward(FMath::Cos(SquadYawRad), FMath::Sin(SquadYawRad));
	const FVector2D Right(-Forward.Y, Forward.X);
	const FVector Start(ShooterPos.X + Forward.X * 35.0f + Right.X * 30.0f,
		ShooterPos.Y + Forward.Y * 35.0f + Right.Y * 30.0f, SquadGroundZ + 122.0f);
	ShowTracer(SquadTracer, Start, End, 0.24f, false);

	LastCombatText = FString::Printf(TEXT("小队#%d→装甲车 分区=%s 斜角=%.1f° %s 扣血=%.0f | 车HP %.0f→%.0f"),
		Shooter, *Outcome.ZoneLabel, Outcome.ObliquityDeg, *Outcome.ResultLabel, Outcome.Damage, BeforeHP, AfterHP);
	LastCombatColor = Outcome.bPenetrated ? FLinearColor(0.35f, 1.0f, 0.55f) : FLinearColor(1.0f, 0.40f, 0.32f);
	LastCombatTime = Now;
	LogP8(FString::Printf(TEXT("[P8Lab] 开火 方=小队 成员=#%d 开火位置=(%.0f, %.0f) 目标=装甲车 分区=%s 斜角=%.1f° 穿深=%.0f 等效装甲=%.1f 结果=%s 扣血=%.0f 车体世界角=%.1f 炮塔世界角=%.1f 车HP=%.0f->%.0f"),
		Shooter, ShooterPos.X, ShooterPos.Y, *Outcome.ZoneLabel, Outcome.ObliquityDeg, PenetrationPower, Outcome.EffectiveArmor, *Outcome.ResultLabel, Outcome.Damage,
		HullYaw, Vehicle->GetTurretYaw(), BeforeHP, AfterHP), FLinearColor(0.45f, 0.75f, 1.0f));

	if (VehicleHP <= 0.0f)
	{
		MarkVehicleDestroyed();
	}
}

void ARTSVehicleLabGameMode::MarkVehicleDestroyed()
{
	bVehicleDestroyed = true;
	VehicleHP = 0.0f;
	if (Vehicle)
	{
		Vehicle->ClearFireOrder();
		Vehicle->SetDisabled(true);
	}
	const FVector Loc = Vehicle ? Vehicle->GetActorLocation() : FVector::ZeroVector;
	LogP8(FString::Printf(TEXT("[P8Lab] 装甲车失去战斗力 HP=0 位置=(%.0f, %.0f) 不可动不可射"), Loc.X, Loc.Y),
		FLinearColor(1.0f, 0.35f, 0.30f));
	SetNote(TEXT("装甲车已瘫痪，按 R 重置双方"));
}

void ARTSVehicleLabGameMode::MarkSquadDestroyed()
{
	bSquadDestroyed = true;
	SquadHP = 0.0f;
	bSquadMoving = false;
	bSquadHasMoveOrder = false;
	bSquadArrived = false;
	for (int32 i = 0; i < 3; ++i)
	{
		SquadMemberGoal[i] = SquadMemberPos[i];
		SquadMemberPath[i].Reset();
		SquadMemberWaypoint[i] = 0;
		SquadMemberVel[i] = FVector2D::ZeroVector;
		bSquadMemberNoPath[i] = false;
	}
	ApplySquadTint(true);
	UpdateSquadVisuals();
	const FVector2D Center = GetSquadCenter2D();
	LogP8(FString::Printf(TEXT("[P8Lab] 小队失去战斗力 HP=0 中心=(%.0f, %.0f) 不可动不可射"), Center.X, Center.Y),
		FLinearColor(0.45f, 0.75f, 1.0f));
	SetNote(TEXT("小队已瘫痪，按 R 重置双方"));
}

void ARTSVehicleLabGameMode::ResetBothSides()
{
	if (Vehicle)
	{
		Vehicle->ResetPose();
	}
	VehicleHP = VehicleMaxHP;
	VehicleCooldown = 0.0f;
	bVehicleDestroyed = false;
	ResetSquadState();
	bSquadSelected = false;
	LastCombatText.Empty();
	LastCombatColor = FLinearColor(0.9f, 0.92f, 0.96f);
	LastCombatTime = -100.0;
	if (VehicleTracer)
	{
		VehicleTracer->SetVisibility(false);
	}
	if (SquadTracer)
	{
		SquadTracer->SetVisibility(false);
	}
	VehicleTracerUntil = 0.0f;
	SquadTracerUntil = 0.0f;
	UpdateSquadVisuals();
	SetNote(TEXT("已重置双方"));
	LogP8(FString::Printf(TEXT("[P8Lab] 重置双方 装甲车=(%.0f, %.0f) 车体角=0.0 炮塔世界角=0.0 车HP=%.0f 小队正面=(440,-120)(470,0)(440,120) 朝向=180.0 小队HP=%.0f 当前选中=装甲车"),
		VehicleSpawnLocation.X, VehicleSpawnLocation.Y, VehicleMaxHP, SquadMaxHP), FLinearColor(0.55f, 0.85f, 1.0f));
}
