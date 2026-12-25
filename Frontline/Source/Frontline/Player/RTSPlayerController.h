// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "GameFramework/PlayerController.h"
#include "RTSPlayerController.generated.h"

UCLASS()
class FRONTLINE_API ARTSPlayerController : public APlayerController
{
	GENERATED_BODY()

public:
	ARTSPlayerController();
	virtual void FlushPressedKeys() override;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;
	virtual void SetupInputComponent() override;
	virtual void ProcessPlayerInput(float DeltaTime, bool bGamePaused) override;

private:
	void OnMovePressed(FKey Key);
	void OnMoveReleased(FKey Key);
	void StartDrag();
	void StopDrag();
	void ReadDragX(float Value);
	void ReadDragY(float Value);
	void ZoomIn();
	void ZoomOut();
	void ToggleCameraPause();
	void SyncPauseState();
	void DrawPauseNotice(AHUD* HUD, class UCanvas* Canvas) const;
	void ClearCameraIntent();
	void StartSelectionGesture();
	void FinishSelectionGesture();
	void UpdateSelectionGesture();
	void CancelSelectionGesture();
	bool ReadSelectionCursor(FVector2D& Position) const;
	void ApplySelection(const TSet<FName>& Groups);
	void DrawSelection(AHUD& HUD) const;
	void IssueOrder();
	bool TraceOrderGround(const FVector2D& Cursor, FVector& OutDestination, FVector& OutHitLocation) const;
	void DrawOrderHUD(AHUD& HUD) const;
	void DrawTacticalHUD(AHUD& HUD) const;
	void CycleFormation();
	void StopSelectedOrders();
	void OrderSelectedCover();
	void OrderSelectedRetreat();
	void OnHoldPositionPressed();
	void OnGarrisonTogglePressed();
	void OnSupplyReplacementPressed();
	void OnSupplyReinforcementPressed();
	void CycleFriendlySquad();
	void FinalizeARelease();
	void TryArmAttackMove();
	void CancelAttackMoveMode(const FString& NoticeText, bool bShowNotice);
	void IssueAttackMoveOrder();
	bool FindPriorityTargetAtCursor(const FVector2D& Cursor, FName& OutTargetKey, FVector& OutTargetLocation) const;
	void IssueAttackOrder(const FVector2D& Cursor, const TArray<FName>& SortedGroups, FName TargetKey, const FVector& TargetLocation, bool bQueueRequested);
	void LogP2(const FString& Message) const;
	void CollectSelectedCombatGroups(TArray<FName>& OutGroups) const;
	void OnHotkeyPressed(FKey Key);
	void ApplySelectionActors(const TArray<AActor*>& Actors);
	FString FormationName() const;
	void AddOrderMarker(const FVector& WorldLocation, bool bHasWorld, const FVector2D& ScreenLocation, bool bValid, const FString& Label) const;
	void SetOrderNotice(const FString& Text, bool bValid, bool bPartial = false) const;
	void UnbindSelectionActor(AActor& Actor);
	void OnEnterPressed();
	bool IsCampaignInputBlocked() const;
	void RestartCampaignLevel();

	UFUNCTION()
	void OnSelectionActorDestroyed(AActor* Actor);
	UFUNCTION()
	void OnSelectionActorEndPlay(AActor* Actor, EEndPlayReason::Type Reason);

	UFUNCTION(Exec)
	void RTSSelectionStatus();
	UFUNCTION(Exec)
	void RTSSelectionCursor(int32 X, int32 Y);
	FVector2D GetEdgePan();

	// Development console probe: camera pose, targets, held input and pause state.
	UFUNCTION(Exec)
	void RTSCameraStatus();
	UFUNCTION(Exec)
	void RTSQueueStatus();

	UPROPERTY(EditDefaultsOnly, Category="RTS|Input")
	bool bEnableEdgePan = false;

	UPROPERTY(EditDefaultsOnly, Category="RTS|Input", meta=(ClampMin="1"))
	float EdgePanPixels = 24.0f;

	uint8 HeldMoveKeys = 0;
	bool bDragging = false;
	bool bDiscardDragDelta = false;
	bool bWasPaused = false;
	bool bEdgePanArmed = false;
	bool bAKeyDown = false;
	double AKeyPressRealTime = 0.0;
	bool bAttackMovePending = false;
	double AttackMoveArmedRealTime = 0.0;
	bool bCampaignRestartPending = false;
	bool bCampaignInputBlockedLast = false;
	FName LastTabGroup = NAME_None;
	FVector2D DragDelta = FVector2D::ZeroVector;
	float WheelSteps = 0.0f;

	TArray<TWeakObjectPtr<AActor>> SelectedActors;
	TArray<TWeakObjectPtr<AActor>> HotkeyGroups[9];
	uint8 FormationIndex = 0;
	FVector2D SelectionStart = FVector2D::ZeroVector;
	FVector2D SelectionEnd = FVector2D::ZeroVector;
	bool bSelecting = false;
	bool bMarquee = false;

	struct FOrderMarker
	{
		FVector WorldLocation = FVector::ZeroVector;
		FVector2D ScreenLocation = FVector2D::ZeroVector;
		bool bHasWorldLocation = true;
		bool bValid = true;
		double StartTime = 0.0;
		double Duration = 2.6;
		FString Label;
	};

	struct FOrderNotice
	{
		FString Text;
		bool bValid = true;
		bool bPartial = false;
		double StartTime = -10000.0;
		double Duration = 2.6;
	};

	mutable TArray<FOrderMarker> OrderMarkers;
	mutable FOrderNotice OrderNotice;
};
