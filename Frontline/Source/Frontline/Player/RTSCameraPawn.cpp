// Copyright Epic Games, Inc. All Rights Reserved.

#include "RTSCameraPawn.h"

#include "Camera/CameraComponent.h"
#include "Components/SceneComponent.h"

DEFINE_LOG_CATEGORY_STATIC(LogRTSCamera, Log, All);

namespace
{
	float ResponseAlpha(float Rate, float DeltaSeconds)
	{
		return Rate > 0.0f ? 1.0f - FMath::Exp(-Rate * DeltaSeconds) : 1.0f;
	}

	const TCHAR* ZoomBandName(int32 Band)
	{
		return Band == 0 ? TEXT("Near") : (Band == 1 ? TEXT("Mid") : TEXT("Far"));
	}
}

ARTSCameraPawn::ARTSCameraPawn()
{
	SetRootComponent(CreateDefaultSubobject<USceneComponent>(TEXT("FocusRoot")));
	Camera = CreateDefaultSubobject<UCameraComponent>(TEXT("Camera"));
	Camera->SetupAttachment(GetRootComponent());
	Camera->bUsePawnControlRotation = false;
	Camera->SetFieldOfView(55.0f);
	SetActorEnableCollision(false);
	bFindCameraComponentWhenViewTarget = true;
}

void ARTSCameraPawn::BeginPlay()
{
	Super::BeginPlay();
	// Keep PlayerStart yaw; the horizontal anchor deliberately starts closer to map center.
	SetActorRotation(FRotator(0.0, GetActorRotation().Yaw, 0.0));
	TargetFocus = ConstrainPan(InitialFocus);
	SetActorLocation(FVector(TargetFocus.X, TargetFocus.Y, GroundPlaneZ));
	MinHeight = FMath::Max(100.0f, MinHeight);
	MaxHeight = FMath::Max(MinHeight, MaxHeight);
	CurrentHeight = TargetHeight = FMath::Clamp(InitialHeight, MinHeight, MaxHeight);
	DownPitchDegrees = FMath::Clamp(DownPitchDegrees, 15.0f, 89.0f);
	ZoomBand = GetZoomBand();
	ApplyCameraPose();
	LogCameraState(TEXT("BeginPlay"));
}

void ARTSCameraPawn::UpdateCameraInput(float DeltaSeconds, FVector2D PanAxis, FVector2D DragDelta, float WheelSteps)
{
	if (DeltaSeconds <= 0.0f)
	{
		return;
	}

	const auto PlaneDelta = [this](FVector2D Axes)
	{
		const FVector WorldDelta = GetActorForwardVector() * Axes.X + GetActorRightVector() * Axes.Y;
		return FVector2D(WorldDelta.X, WorldDelta.Y);
	};
	const FVector2D KeyboardStep = PlaneDelta(PanAxis.GetClampedToMaxSize(1.0)) * (GetPanSpeed() * DeltaSeconds);
	// Grab the ground: moving the mouse right/up shifts the viewpoint left/back.
	const FVector2D DragStep = PlaneDelta(FVector2D(-DragDelta.Y, -DragDelta.X)) * DragUnitsPerPixel;
	TargetFocus = ConstrainPan(TargetFocus + SoftenPan(TargetFocus, KeyboardStep + DragStep));
	const FVector Location = GetActorLocation();
	const FVector2D Focus = ConstrainPan(FMath::Lerp(FVector2D(Location.X, Location.Y), TargetFocus, ResponseAlpha(PanResponse, DeltaSeconds)));
	SetActorLocation(FVector(Focus.X, Focus.Y, GroundPlaneZ));

	TargetHeight = FMath::Clamp(TargetHeight - WheelSteps * ZoomStep, MinHeight, MaxHeight);
	CurrentHeight = FMath::Clamp(FMath::Lerp(CurrentHeight, TargetHeight, ResponseAlpha(ZoomResponse, DeltaSeconds)), MinHeight, MaxHeight);
	if (FMath::IsNearlyEqual(CurrentHeight, TargetHeight, 0.1f))
	{
		CurrentHeight = TargetHeight;
	}
	ApplyCameraPose();

	const int32 NewBand = GetZoomBand();
	if (NewBand != ZoomBand)
	{
		ZoomBand = NewBand;
		LogCameraState(TEXT("ZoomBand"));
	}

	const FVector2D Low = ConstrainPan(FVector2D(-TNumericLimits<double>::Max(), -TNumericLimits<double>::Max()));
	const FVector2D High = ConstrainPan(FVector2D(TNumericLimits<double>::Max(), TNumericLimits<double>::Max()));
	const uint8 NewBoundaryMask = (Focus.X <= Low.X + 1.0 ? 1 : 0) | (Focus.X >= High.X - 1.0 ? 2 : 0)
		| (Focus.Y <= Low.Y + 1.0 ? 4 : 0) | (Focus.Y >= High.Y - 1.0 ? 8 : 0);
	const bool bReachedBoundary = (NewBoundaryMask & ~BoundaryMask) != 0;
	BoundaryMask = NewBoundaryMask;
	if (bReachedBoundary)
	{
		LogCameraState(TEXT("PanLimit"));
	}
}

void ARTSCameraPawn::FocusTacticalMap(FVector2D GroundPoint)
{
	TargetFocus = ConstrainPan(GroundPoint);
	SetActorLocation(FVector(TargetFocus.X, TargetFocus.Y, GroundPlaneZ));
	LogCameraState(TEXT("TacticalMap"));
}

void ARTSCameraPawn::ResetCameraInput()
{
	const FVector Location = GetActorLocation();
	TargetFocus = FVector2D(Location.X, Location.Y);
	TargetHeight = CurrentHeight;
}

FVector2D ARTSCameraPawn::ConstrainPan(FVector2D Position) const
{
	return FVector2D(
		FMath::Clamp(Position.X, FMath::Min(PanMin.X, PanMax.X), FMath::Max(PanMin.X, PanMax.X)),
		FMath::Clamp(Position.Y, FMath::Min(PanMin.Y, PanMax.Y), FMath::Max(PanMin.Y, PanMax.Y)));
}

FVector2D ARTSCameraPawn::SoftenPan(FVector2D Position, FVector2D Delta) const
{
	const auto AxisStep = [this](double Value, double Step, double BoundA, double BoundB)
	{
		if (BoundarySoftZone <= 0.0f || Step == 0.0)
		{
			return Step;
		}
		const double Remaining = Step > 0.0 ? FMath::Max(BoundA, BoundB) - Value : Value - FMath::Min(BoundA, BoundB);
		const double T = FMath::Clamp(Remaining / BoundarySoftZone, 0.0, 1.0);
		return Step * FMath::Lerp(0.12, 1.0, T * T * (3.0 - 2.0 * T));
	};
	return FVector2D(AxisStep(Position.X, Delta.X, PanMin.X, PanMax.X), AxisStep(Position.Y, Delta.Y, PanMin.Y, PanMax.Y));
}

void ARTSCameraPawn::ApplyCameraPose()
{
	const double BackDistance = CurrentHeight / FMath::Tan(FMath::DegreesToRadians(static_cast<double>(DownPitchDegrees)));
	Camera->SetRelativeLocationAndRotation(FVector(-BackDistance, 0.0, CurrentHeight), FRotator(-DownPitchDegrees, 0.0, 0.0));
}

float ARTSCameraPawn::GetPanSpeed() const
{
	const float T = FMath::GetRangePct(MinHeight, MaxHeight, CurrentHeight);
	return T < 0.5f ? FMath::Lerp(NearPanSpeed, MidPanSpeed, T * 2.0f) : FMath::Lerp(MidPanSpeed, FarPanSpeed, T * 2.0f - 1.0f);
}

int32 ARTSCameraPawn::GetZoomBand() const
{
	const float T = FMath::GetRangePct(MinHeight, MaxHeight, CurrentHeight);
	return T < 1.0f / 3.0f ? 0 : (T < 2.0f / 3.0f ? 1 : 2);
}

void ARTSCameraPawn::LogCameraState(const TCHAR* Context) const
{
	const FVector Focus = GetActorLocation();
	UE_LOG(LogRTSCamera, Display, TEXT("%s Pawn=%s Focus=(%.2f,%.2f,%.2f) Target=(%.2f,%.2f) Height=%.2f TargetHeight=%.2f View=(%s) Yaw=%.1f Pitch=-%.1f Band=%s Limits=%u"),
		Context, *GetName(), Focus.X, Focus.Y, Focus.Z, TargetFocus.X, TargetFocus.Y, CurrentHeight, TargetHeight,
		*Camera->GetComponentLocation().ToCompactString(), GetActorRotation().Yaw, DownPitchDegrees, ZoomBandName(ZoomBand), static_cast<uint32>(BoundaryMask));
}
