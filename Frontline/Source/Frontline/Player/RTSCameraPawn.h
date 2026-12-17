// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "GameFramework/Pawn.h"
#include "RTSCameraPawn.generated.h"

class UCameraComponent;

UCLASS()
class FRONTLINE_API ARTSCameraPawn : public APawn
{
	GENERATED_BODY()

public:
	ARTSCameraPawn();
	void UpdateCameraInput(float DeltaSeconds, FVector2D PanAxis, FVector2D DragDelta, float WheelSteps);
	void ResetCameraInput();
	void FocusTacticalMap(FVector2D GroundPoint);
	void LogCameraState(const TCHAR* Context) const;

protected:
	virtual void BeginPlay() override;

private:
	FVector2D ConstrainPan(FVector2D Position) const;
	FVector2D SoftenPan(FVector2D Position, FVector2D Delta) const;
	void ApplyCameraPose();
	float GetPanSpeed() const;
	int32 GetZoomBand() const;

	UPROPERTY(VisibleAnywhere, Category="RTS|Camera")
	TObjectPtr<UCameraComponent> Camera;

	// Bounds apply to the ground observation point, not the camera location or frustum.
	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan")
	FVector2D PanMin = FVector2D(-7000.0, -6000.0);

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan")
	FVector2D PanMax = FVector2D(7000.0, 6000.0);

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan", meta=(ClampMin="0"))
	float BoundarySoftZone = 850.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan", meta=(ClampMin="0"))
	float NearPanSpeed = 1700.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan", meta=(ClampMin="0"))
	float MidPanSpeed = 3200.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan", meta=(ClampMin="0"))
	float FarPanSpeed = 5300.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan", meta=(ClampMin="0"))
	float PanResponse = 16.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Pan", meta=(ClampMin="0"))
	float DragUnitsPerPixel = 10.5f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Camera")
	FVector2D InitialFocus = FVector2D(-1800.0, -1500.0);

	UPROPERTY(EditDefaultsOnly, Category="RTS|Camera")
	float GroundPlaneZ = 0.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Camera", meta=(ClampMin="15", ClampMax="89"))
	float DownPitchDegrees = 63.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Zoom", meta=(ClampMin="100"))
	float MinHeight = 3600.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Zoom", meta=(ClampMin="100"))
	float MaxHeight = 12000.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Zoom", meta=(ClampMin="100"))
	float InitialHeight = 8000.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Zoom", meta=(ClampMin="0"))
	float ZoomStep = 650.0f;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Zoom", meta=(ClampMin="0.1"))
	float ZoomResponse = 11.0f;

	FVector2D TargetFocus = FVector2D::ZeroVector;
	float CurrentHeight = 0.0f;
	float TargetHeight = 0.0f;
	int32 ZoomBand = INDEX_NONE;
	uint8 BoundaryMask = 0;
};
