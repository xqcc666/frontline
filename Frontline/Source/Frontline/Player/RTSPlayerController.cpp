// Copyright Epic Games, Inc. All Rights Reserved.

#include "RTSPlayerController.h"

#include "Components/InputComponent.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet/GameplayStatics.h"
#include "HAL/PlatformTime.h"
#include "../Combat/RTSCombatSimulation.h"
#include "../Selection/RTSSelectable.h"
#include "../Selection/RTSSelectionMember.h"
#include "../Selection/RTSSelectionHUD.h"
#include "../Squads/RTSSquadMovementSubsystem.h"
#include "CollisionQueryParams.h"
#include "GameFramework/HUD.h"
#include "InputCoreTypes.h"
#include "RTSCameraPawn.h"
#include "Widgets/SViewport.h"

DEFINE_LOG_CATEGORY_STATIC(LogRTSInput, Log, All);

namespace
{
	constexpr double MarqueeThreshold = 6.0;
	constexpr double AttackMoveTapMaxSeconds = 0.55;
	bool GCampaignScreenMessagesSuppressed = false;
	bool GCampaignScreenMessagesPrevDisplay = true;

	void SetCampaignScreenMessagesSuppressed(bool bSuppress)
	{
		if (!GEngine)
		{
			return;
		}
		if (bSuppress && !GCampaignScreenMessagesSuppressed)
		{
			GCampaignScreenMessagesPrevDisplay = GEngine->bEnableOnScreenDebugMessagesDisplay != 0;
			GEngine->bEnableOnScreenDebugMessagesDisplay = 0;
			GCampaignScreenMessagesSuppressed = true;
		}
		else if (!bSuppress && GCampaignScreenMessagesSuppressed)
		{
			GEngine->bEnableOnScreenDebugMessagesDisplay = GCampaignScreenMessagesPrevDisplay ? 1 : 0;
			GCampaignScreenMessagesSuppressed = false;
		}
	}

	IRTSSelectable* Eligible(AActor* Actor)
	{
		if (!IsValid(Actor) || Actor->IsHidden() || Actor->IsActorBeingDestroyed())
		{
			return nullptr;
		}
		if (const ARTSSelectionMember* CombatMember = Cast<ARTSSelectionMember>(Actor); CombatMember && CombatMember->IsCombatFogHidden())
		{
			return nullptr;
		}
		IRTSSelectable* Candidate = Cast<IRTSSelectable>(Actor);
		return Candidate && Candidate->GetSelectionActor() == Actor && Candidate->IsSelectionEligible()
			&& !Candidate->GetSelectionGroupKey().IsNone() ? Candidate : nullptr;
	}

	FBox2D MarqueeBox(const FVector2D& Start, const FVector2D& End)
	{
		FBox2D Box(ForceInit);
		Box += Start;
		Box += End;
		return Box;
	}

	constexpr uint8 ForwardBit = 1 << 0;
	constexpr uint8 BackBit = 1 << 1;
	constexpr uint8 LeftBit = 1 << 2;
	constexpr uint8 RightBit = 1 << 3;

	uint8 MoveBit(const FKey& Key)
	{
		if (Key == EKeys::W) { return ForwardBit; }
		if (Key == EKeys::S) { return BackBit; }
		if (Key == EKeys::A) { return LeftBit; }
		if (Key == EKeys::D) { return RightBit; }
		return 0;
	}

	FString OrderResultText(ERTSSquadOrderResult Result)
	{
		switch (Result)
		{
		case ERTSSquadOrderResult::Paused: return TEXT("已暂停");
		case ERTSSquadOrderResult::UnknownGroup: return TEXT("队伍不存在");
		case ERTSSquadOrderResult::NoMembers: return TEXT("队伍没有可用成员");
		case ERTSSquadOrderResult::InvalidTarget: return TEXT("落点无法站立或不在同一地面层");
		case ERTSSquadOrderResult::InvalidParameters: return TEXT("指令参数无效");
		case ERTSSquadOrderResult::NoSpace: return TEXT("附近没有可用落位");
		case ERTSSquadOrderResult::NoPath: return TEXT("无法到达该落点");
		case ERTSSquadOrderResult::Protected: return TEXT("撤退中锁定 · 不可打断");
		case ERTSSquadOrderResult::TargetLost: return TEXT("目标已失效");
		case ERTSSquadOrderResult::Terminal: return TEXT("战斗已结束");
		case ERTSSquadOrderResult::QueueFull: return TEXT("指令队列已满");
		case ERTSSquadOrderResult::StaleSequence: return TEXT("指令已过期");
		case ERTSSquadOrderResult::Unsupported: return TEXT("不支持该指令");
		case ERTSSquadOrderResult::Stalled: return TEXT("移动受阻");
		case ERTSSquadOrderResult::TimedOut: return TEXT("移动超时");
		default: return TEXT("指令被拒绝");
		}
	}

	FString SquadNoticeName(FName GroupKey)
	{
		const FString Key = GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1"))) { return TEXT("G1 蓝队"); }
		if (Key.EndsWith(TEXT("G3"))) { return TEXT("G3 青队"); }
		if (Key.EndsWith(TEXT("G2"))) { return TEXT("G2 红队"); }
		if (Key.EndsWith(TEXT("G5"))) { return TEXT("G5 反甲"); }
		if (Key.EndsWith(TEXT("G6"))) { return TEXT("G6 装甲车"); }
		if (Key.EndsWith(TEXT("G7"))) { return TEXT("G7 装甲车"); }
		return Key;
	}

	FString ShortUnitLabel(FName Key)
	{
		FString Text = Key.ToString();
		Text.RemoveFromStart(TEXT("P02_Combat_"));
		Text.RemoveFromStart(TEXT("P02_"));
		return Text;
	}

	void SubmitOrderBatch(URTSSquadMovementSubsystem& System, const TArray<FName>& SortedGroups, const FRTSSquadOrder& Order,
		int32& OutAccepted, int32& OutImmediate, int32& OutQueued, int32& OutReplaced, int32& OutFailed, FString& OutFailureReason)
	{
		OutAccepted = 0;
		OutImmediate = 0;
		OutQueued = 0;
		OutReplaced = 0;
		OutFailed = 0;
		OutFailureReason.Reset();
		for (FName Group : SortedGroups)
		{
			uint64 LastReplacedSequence = 0;
			for (const FRTSSquadFeedback& Entry : System.GetRecentFeedback())
			{
				if (Entry.Group == Group && Entry.Result == ERTSSquadOrderResult::Replaced)
				{
					LastReplacedSequence = FMath::Max(LastReplacedSequence, Entry.Sequence);
				}
			}
			FRTSSquadOrder Request = Order;
			Request.Sequence = 0;
			const FRTSSquadFeedback Feedback = System.SubmitOrder(Group, Request);
			if (Feedback.Result == ERTSSquadOrderResult::Queued)
			{
				++OutAccepted;
				++OutQueued;
			}
			else if (Feedback.Result == ERTSSquadOrderResult::Accepted || Feedback.Result == ERTSSquadOrderResult::Replaced)
			{
				++OutAccepted;
				++OutImmediate;
				bool bReplaced = Feedback.Result == ERTSSquadOrderResult::Replaced;
				if (!bReplaced)
				{
					for (const FRTSSquadFeedback& Entry : System.GetRecentFeedback())
					{
						if (Entry.Group == Group && Entry.Result == ERTSSquadOrderResult::Replaced && Entry.Sequence > LastReplacedSequence)
						{
							bReplaced = true;
							break;
						}
					}
				}
				if (bReplaced)
				{
					++OutReplaced;
				}
			}
			else
			{
				++OutFailed;
				if (OutFailureReason.IsEmpty())
				{
					OutFailureReason = OrderResultText(Feedback.Result);
				}
			}
		}
	}

	void DrawCombatOverlay(const APlayerController& Player, AHUD& HUD, const TArray<FName>& SelectedGroups)
	{
		UWorld* World = Player.GetWorld();
		const URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		if (!Simulation || !Simulation->IsScenarioStarted())
		{
			return;
		}
		int32 Width = 0, Height = 0;
		Player.GetViewportSize(Width, Height);
		const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
		RTSSelectionHUD::DrawCombatHUD(HUD, Player, Snapshot, Simulation->GetRecentEvents(), SelectedGroups, Simulation->GetTuning(), Width, Height);
	}
}

ARTSPlayerController::ARTSPlayerController()
{
	bShowMouseCursor = true;
	DefaultMouseCursor = EMouseCursor::Default;
}

void ARTSPlayerController::BeginPlay()
{
	Super::BeginPlay();
	if (IsLocalController())
	{
		FInputModeGameAndUI InputMode;
		InputMode.SetHideCursorDuringCapture(false);
		InputMode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
		if (const UGameViewportClient* ViewportClient = GetWorld()->GetGameViewport())
		{
			InputMode.SetWidgetToFocus(ViewportClient->GetGameViewportWidget());
		}
		SetInputMode(InputMode);

		// Weak binding to the local controller; no gameplay timer or focusable widget.
		AHUD::OnHUDPostRender.AddUObject(this, &ARTSPlayerController::DrawPauseNotice);
	}
}

void ARTSPlayerController::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	SetCampaignScreenMessagesSuppressed(false);
	AHUD::OnHUDPostRender.RemoveAll(this);
	CancelSelectionGesture();
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (AActor* Actor = Weak.Get()) { UnbindSelectionActor(*Actor); }
	}
	SelectedActors.Reset();
	for (TArray<TWeakObjectPtr<AActor>>& Group : HotkeyGroups) { Group.Reset(); }
	OrderMarkers.Reset();
	Super::EndPlay(EndPlayReason);
}

void ARTSPlayerController::SetupInputComponent()
{
	Super::SetupInputComponent();
	for (const FKey& Key : {EKeys::W, EKeys::A, EKeys::S, EKeys::D})
	{
		InputComponent->BindKey(Key, IE_Pressed, this, &ARTSPlayerController::OnMovePressed);
		InputComponent->BindKey(Key, IE_Released, this, &ARTSPlayerController::OnMoveReleased);
	}
	InputComponent->BindKey(EKeys::LeftMouseButton, IE_Pressed, this, &ARTSPlayerController::StartSelectionGesture);
	InputComponent->BindKey(EKeys::LeftMouseButton, IE_Released, this, &ARTSPlayerController::FinishSelectionGesture);
	InputComponent->BindKey(EKeys::RightMouseButton, IE_Pressed, this, &ARTSPlayerController::IssueOrder).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::MiddleMouseButton, IE_Pressed, this, &ARTSPlayerController::StartDrag);
	InputComponent->BindKey(EKeys::MiddleMouseButton, IE_Released, this, &ARTSPlayerController::StopDrag);
	InputComponent->BindAxisKey(EKeys::MouseX, this, &ARTSPlayerController::ReadDragX);
	InputComponent->BindAxisKey(EKeys::MouseY, this, &ARTSPlayerController::ReadDragY);
	InputComponent->BindKey(EKeys::MouseScrollUp, IE_Pressed, this, &ARTSPlayerController::ZoomIn);
	InputComponent->BindKey(EKeys::MouseScrollDown, IE_Pressed, this, &ARTSPlayerController::ZoomOut);
	// Leave Escape to the editor's default Stop PIE shortcut.
	InputComponent->BindKey(EKeys::P, IE_Pressed, this, &ARTSPlayerController::ToggleCameraPause).bExecuteWhenPaused = true;
	// Enter confirms the campaign briefing and reopens this level after settlement. Alt+Enter stays with the editor.
	InputComponent->BindKey(EKeys::Enter, IE_Pressed, this, &ARTSPlayerController::OnEnterPressed).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::F, IE_Pressed, this, &ARTSPlayerController::CycleFormation).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::X, IE_Pressed, this, &ARTSPlayerController::StopSelectedOrders).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::C, IE_Pressed, this, &ARTSPlayerController::OrderSelectedCover).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::R, IE_Pressed, this, &ARTSPlayerController::OrderSelectedRetreat).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::H, IE_Pressed, this, &ARTSPlayerController::OnHoldPositionPressed).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::B, IE_Pressed, this, &ARTSPlayerController::OnGarrisonTogglePressed).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::N, IE_Pressed, this, &ARTSPlayerController::OnSupplyReplacementPressed).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::V, IE_Pressed, this, &ARTSPlayerController::OnSupplyReinforcementPressed).bExecuteWhenPaused = true;
	InputComponent->BindKey(EKeys::Tab, IE_Pressed, this, &ARTSPlayerController::CycleFriendlySquad).bExecuteWhenPaused = true;
	for (const FKey& Key : {EKeys::One, EKeys::Two, EKeys::Three, EKeys::Four, EKeys::Five, EKeys::Six, EKeys::Seven, EKeys::Eight, EKeys::Nine})
	{
		InputComponent->BindKey(Key, IE_Pressed, this, &ARTSPlayerController::OnHotkeyPressed).bExecuteWhenPaused = true;
	}
}

void ARTSPlayerController::ProcessPlayerInput(float DeltaTime, bool bGamePaused)
{
	SyncPauseState();
	if (bGamePaused) { CancelSelectionGesture(); }
	const bool bCampaignBlocked = IsCampaignInputBlocked();
	if (bCampaignBlocked != bCampaignInputBlockedLast)
	{
		bCampaignInputBlockedLast = bCampaignBlocked;
		if (bCampaignBlocked)
		{
			ClearCameraIntent();
		}
	}
	Super::ProcessPlayerInput(DeltaTime, bGamePaused);
	SyncPauseState();
	UpdateSelectionGesture();

	if (bAKeyDown && !IsInputKeyDown(EKeys::A))
	{
		FinalizeARelease();
	}
	if (bAttackMovePending)
	{
		UWorld* World = GetWorld();
		const URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
		const bool bTerminal = Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing;
		bool bHasSelection = false;
		for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
		{
			if (Eligible(Weak.Get())) { bHasSelection = true; break; }
		}
		if (IsPaused() || (World && World->IsPaused()))
		{
			CancelAttackMoveMode(TEXT("已暂停 · 已取消攻击移动"), true);
			LogP2(TEXT("AttackMoveCancel reason=Paused"));
		}
		else if (bTerminal)
		{
			CancelAttackMoveMode(TEXT("战斗已结束 · 已取消攻击移动"), true);
			LogP2(TEXT("AttackMoveCancel reason=Terminal"));
		}
		else if (!bHasSelection)
		{
			CancelAttackMoveMode(TEXT("未选中队伍 · 已取消攻击移动"), true);
			LogP2(TEXT("AttackMoveCancel reason=NoSelection"));
		}
	}

	if (ARTSCameraPawn* CameraPawn = Cast<ARTSCameraPawn>(GetPawn()); IsValid(CameraPawn) && !bGamePaused && !IsPaused() && !bCampaignBlocked)
	{
		FVector2D PanAxis(
			int32((HeldMoveKeys & ForwardBit) != 0) - int32((HeldMoveKeys & BackBit) != 0),
			int32((HeldMoveKeys & RightBit) != 0) - int32((HeldMoveKeys & LeftBit) != 0));
		if (HeldMoveKeys == 0 && !bDragging)
		{
			PanAxis = GetEdgePan();
		}
		CameraPawn->UpdateCameraInput(DeltaTime, PanAxis, bDragging && !bDiscardDragDelta ? DragDelta : FVector2D::ZeroVector, WheelSteps);
	}
	DragDelta = FVector2D::ZeroVector;
	bDiscardDragDelta = false;
	WheelSteps = 0.0f;
}

void ARTSPlayerController::OnMovePressed(FKey Key)
{
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (!IsPaused())
	{
		if (Key == EKeys::A && !bAKeyDown)
		{
			bAKeyDown = true;
			AKeyPressRealTime = FPlatformTime::Seconds();
		}
		HeldMoveKeys |= MoveBit(Key);
	}
}

void ARTSPlayerController::OnMoveReleased(FKey Key)
{
	if (Key == EKeys::A)
	{
		FinalizeARelease();
	}
	HeldMoveKeys &= ~MoveBit(Key);
}

void ARTSPlayerController::StartDrag()
{
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (!IsPaused())
	{
		CancelSelectionGesture();
		bDragging = true;
		bDiscardDragDelta = true;
		DragDelta = FVector2D::ZeroVector;
	}
}

void ARTSPlayerController::StopDrag()
{
	bDragging = false;
	bDiscardDragDelta = false;
	DragDelta = FVector2D::ZeroVector;
}

void ARTSPlayerController::ReadDragX(float Value)
{
	if (bDragging && !IsPaused()) { DragDelta.X = Value; }
}

void ARTSPlayerController::ReadDragY(float Value)
{
	if (bDragging && !IsPaused()) { DragDelta.Y = Value; }
}

void ARTSPlayerController::ZoomIn()
{
	if (!IsCampaignInputBlocked() && !IsPaused()) { WheelSteps += 1.0f; }
}

void ARTSPlayerController::ZoomOut()
{
	if (!IsCampaignInputBlocked() && !IsPaused()) { WheelSteps -= 1.0f; }
}

void ARTSPlayerController::ToggleCameraPause()
{
	if (IsCampaignInputBlocked())
	{
		return;
	}
	SetPause(!IsPaused());
	SyncPauseState();
}

void ARTSPlayerController::SyncPauseState()
{
	const bool bPaused = IsPaused();
	if (bPaused != bWasPaused)
	{
		const bool bHadPendingAttackMove = bAttackMovePending;
		bWasPaused = bPaused;
		// Only fresh IE_Pressed events can re-arm movement or drag after resuming.
		ClearCameraIntent();
		if (bPaused && bHadPendingAttackMove)
		{
			SetOrderNotice(TEXT("已暂停 · 已取消攻击移动"), false);
			UE_LOG(LogRTSInput, Display, TEXT("RTSP2 AttackMoveCancel reason=Paused"));
		}
		UE_LOG(LogRTSInput, Display, TEXT("RTS Pause=%s Controller=%s (input and smoothing cleared)"), bPaused ? TEXT("On") : TEXT("Off"), *GetName());
		RTSCameraStatus();
	}
}

void ARTSPlayerController::DrawPauseNotice(AHUD* HUD, UCanvas* /*DebugCanvas*/) const
{
	if (!HUD || HUD->GetOwningPlayerController() != this)
	{
		return;
	}
	bool bCampaignOverlayOnly = false;
	bool bCampaignActive = false;
	if (const UWorld* World = GetWorld())
	{
		if (const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>(); Simulation && Simulation->IsScenarioStarted())
		{
			const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
			bCampaignActive = Snapshot.bCampaignEnabled;
			bCampaignOverlayOnly = Snapshot.bCampaignEnabled
				&& (Snapshot.bCampaignBriefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Briefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Resolved);
		}
	}
	SetCampaignScreenMessagesSuppressed(bCampaignActive);
	TArray<FName> SelectedCombatGroups;
	int32 Width = 0, Height = 0;
	GetViewportSize(Width, Height);
	if (!bCampaignOverlayOnly)
	{
		DrawSelection(*HUD);
		DrawOrderHUD(*HUD);
		DrawTacticalHUD(*HUD);
		CollectSelectedCombatGroups(SelectedCombatGroups);
		// Publish this frame's queue bounds before laying out the map.
		RTSSelectionHUD::DrawOrderQueueHUD(*HUD, *this, SelectedCombatGroups, Width, Height);
	}
	DrawCombatOverlay(*this, *HUD, SelectedCombatGroups);
	if (!IsPaused())
	{
		return;
	}

	const FString Notice = NSLOCTEXT("RTSPlayerController", "PauseNotice", "已暂停 · 按 P 继续").ToString();
	UFont* Font = GEngine->GetLargeFont();
	if (!Font || Width <= 0 || Height <= 0)
	{
		return;
	}

	// Use the gameplay HUD canvas, not the debug canvas (which can be DPI-scaled differently).
	const float Scale = FMath::Clamp(Height / 900.0f, 0.85f, 2.0f);
	float TextWidth = 0.0f, TextHeight = 0.0f;
	HUD->GetTextSize(Notice, TextWidth, TextHeight, Font, Scale);
	const float PadX = 24.0f * Scale;
	const float PadY = 13.0f * Scale;
	const float PanelWidth = TextWidth + 2.0f * PadX;
	const float X = (Width - PanelWidth) * 0.5f;
	const float Y = Height * 0.14f;
	HUD->DrawRect(FLinearColor(0.015f, 0.025f, 0.04f, 0.94f), X, Y, PanelWidth, TextHeight + 2.0f * PadY);
	HUD->DrawRect(FLinearColor(1.0f, 0.66f, 0.18f), X, Y, PanelWidth, 2.0f * Scale);
	HUD->DrawText(Notice, FLinearColor::White, X + PadX, Y + PadY, Font, Scale);
}

void ARTSPlayerController::FlushPressedKeys()
{
	Super::FlushPressedKeys();
	ClearCameraIntent();
}

bool ARTSPlayerController::IsCampaignInputBlocked() const
{
	const UWorld* World = GetWorld();
	const URTSCombatSimulation* Simulation = World ? World->GetSubsystem<URTSCombatSimulation>() : nullptr;
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return false;
	}
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	if (!Snapshot.bCampaignEnabled)
	{
		return false;
	}
	return Snapshot.bCampaignBriefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Briefing
		|| Snapshot.CampaignPhase == ERTSCampaignPhase::Resolved || Snapshot.Outcome != ERTSCombatOutcome::Ongoing;
}

void ARTSPlayerController::OnEnterPressed()
{
	// Alt+Enter belongs to the editor/window shortcut and is never consumed here.
	if (IsInputKeyDown(EKeys::LeftAlt) || IsInputKeyDown(EKeys::RightAlt))
	{
		return;
	}
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return;
	}
	const FRTSCombatSnapshot Snapshot = Simulation->GetSnapshot();
	if (!Snapshot.bCampaignEnabled)
	{
		return;
	}
	if (Snapshot.bCampaignBriefing || Snapshot.CampaignPhase == ERTSCampaignPhase::Briefing)
	{
		if (Simulation->IsCampaignBriefingFrozen())
		{
			Simulation->ConfirmBriefing();
		}
		return;
	}
	if (Snapshot.CampaignPhase == ERTSCampaignPhase::Resolved || Snapshot.Outcome != ERTSCombatOutcome::Ongoing)
	{
		RestartCampaignLevel();
	}
}

void ARTSPlayerController::RestartCampaignLevel()
{
	if (bCampaignRestartPending)
	{
		return;
	}
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	const FString MapPackage = UWorld::RemovePIEPrefix(World->GetOutermost()->GetName());
	if (MapPackage.IsEmpty())
	{
		return;
	}
	bCampaignRestartPending = true;
	CancelSelectionGesture();
	ClearCameraIntent();
	UGameplayStatics::OpenLevel(this, FName(*MapPackage), true);
}

void ARTSPlayerController::ClearCameraIntent()
{
	CancelSelectionGesture();
	bAKeyDown = false;
	if (bAttackMovePending)
	{
		bAttackMovePending = false;
		UE_LOG(LogRTSInput, Display, TEXT("RTSP2 AttackMoveCancel reason=ClearInput"));
	}
	HeldMoveKeys = 0;
	WheelSteps = 0.0f;
	bEdgePanArmed = false;
	StopDrag();
	if (ARTSCameraPawn* CameraPawn = Cast<ARTSCameraPawn>(GetPawn()); IsValid(CameraPawn))
	{
		CameraPawn->ResetCameraInput();
	}
}

FVector2D ARTSPlayerController::GetEdgePan()
{
	int32 Width = 0;
	int32 Height = 0;
	float X = 0.0f;
	float Y = 0.0f;
	if (!bEnableEdgePan || !GetMousePosition(X, Y)) { return FVector2D::ZeroVector; }
	GetViewportSize(Width, Height);
	if (Width <= 0 || Height <= 0 || X < 0 || X >= Width || Y < 0 || Y >= Height) { return FVector2D::ZeroVector; }

	if (RTSSelectionHUD::HitTacticalMap(*this, FVector2D(X, Y)) != RTSSelectionHUD::EMapHit::Outside) { return FVector2D::ZeroVector; }
	const float Margin = FMath::Min(EdgePanPixels, 0.25f * FMath::Min(Width, Height));
	const FVector2D Axis(Y < Margin ? 1.0 : (Y >= Height - Margin ? -1.0 : 0.0),
		X < Margin ? -1.0 : (X >= Width - Margin ? 1.0 : 0.0));
	// After pause/focus loss, a stationary cursor at the edge is not fresh input.
	bEdgePanArmed |= Axis.IsZero();
	return bEdgePanArmed ? Axis : FVector2D::ZeroVector;
}

bool ARTSPlayerController::ReadSelectionCursor(FVector2D& Position) const
{
	float X = 0.0f, Y = 0.0f;
	int32 Width = 0, Height = 0;
	GetViewportSize(Width, Height);
	if (!IsLocalController() || !GetMousePosition(X, Y) || X < 0 || Y < 0 || X >= Width || Y >= Height)
	{
		return false;
	}
	Position = FVector2D(X, Y);
	return true;
}

void ARTSPlayerController::StartSelectionGesture()
{
	if (IsCampaignInputBlocked())
	{
		return;
	}
	CancelSelectionGesture();
	if (IsPaused() || bDragging || !ReadSelectionCursor(SelectionStart)) { return; }
	FVector2D Ground;
	const auto MapHit = RTSSelectionHUD::HitTacticalMap(*this, SelectionStart, &Ground);
	if (MapHit == RTSSelectionHUD::EMapHit::Frame) { return; }
	if (bAttackMovePending)
	{
		IssueAttackMoveOrder();
		return;
	}
	if (MapHit == RTSSelectionHUD::EMapHit::Ground)
	{
		if (ARTSCameraPawn* CameraPawn = Cast<ARTSCameraPawn>(GetPawn()); IsValid(CameraPawn))
		{
			CameraPawn->FocusTacticalMap(Ground);
		}
		return;
	}
	bSelecting = true;
	SelectionEnd = SelectionStart;
}

void ARTSPlayerController::CancelSelectionGesture()
{
	bSelecting = false;
	bMarquee = false;
}

void ARTSPlayerController::UpdateSelectionGesture()
{
	if (bSelecting)
	{
		if (IsPaused() || !ReadSelectionCursor(SelectionEnd)
			|| RTSSelectionHUD::HitTacticalMap(*this, SelectionEnd) != RTSSelectionHUD::EMapHit::Outside)
		{
			CancelSelectionGesture();
			return;
		}
		bMarquee |= (SelectionEnd - SelectionStart).SizeSquared() >= FMath::Square(MarqueeThreshold);
	}
}

void ARTSPlayerController::FinishSelectionGesture()
{
	UpdateSelectionGesture();
	if (!bSelecting)
	{
		return;
	}
	const bool bBox = bMarquee;
	CancelSelectionGesture();
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}

	TSet<FName> Groups;
	if (bBox)
	{
		const FBox2D Box = MarqueeBox(SelectionStart, SelectionEnd);
		for (TActorIterator<AActor> It(World, AActor::StaticClass()); It; ++It)
		{
			const IRTSSelectable* Candidate = Eligible(*It);
			FVector2D Pixel;
			// Screen-visible (in front of camera and inside the viewport rectangle),
			// not a per-member occlusion trace. This matches P01-03's anchor rule.
			if (Candidate && ProjectWorldLocationToScreen(Candidate->GetSelectionAnchor(), Pixel) && Box.IsInsideOrOn(Pixel)
				&& RTSSelectionHUD::HitTacticalMap(*this, Pixel) == RTSSelectionHUD::EMapHit::Outside)
			{
				Groups.Add(Candidate->GetSelectionGroupKey());
			}
		}
	}
	else
	{
		FHitResult Hit;
		// Resolve only the nearest Visibility blocker, even if it is not selectable.
		if (GetHitResultAtScreenPosition(SelectionEnd, ECC_Visibility, true, Hit))
		{
			if (const IRTSSelectable* Candidate = Eligible(Hit.GetActor()))
			{
				Groups.Add(Candidate->GetSelectionGroupKey());
			}
		}
	}
	ApplySelection(Groups);
	UE_LOG(LogRTSInput, Display, TEXT("RTSSelection commit Path=%s Start=%s End=%s Groups=%d Members=%d"),
		bBox ? TEXT("marquee") : TEXT("click"), *SelectionStart.ToString(), *SelectionEnd.ToString(), Groups.Num(), SelectedActors.Num());
}

void ARTSPlayerController::UnbindSelectionActor(AActor& Actor)
{
	Actor.OnDestroyed.RemoveDynamic(this, &ARTSPlayerController::OnSelectionActorDestroyed);
	Actor.OnEndPlay.RemoveDynamic(this, &ARTSPlayerController::OnSelectionActorEndPlay);
}

void ARTSPlayerController::ApplySelection(const TSet<FName>& Groups)
{
	TArray<AActor*> Actors;
	if (!Groups.IsEmpty() && GetWorld())
	{
		for (TActorIterator<AActor> It(GetWorld()); It; ++It)
		{
			AActor* Actor = *It;
			if (const IRTSSelectable* Candidate = Eligible(Actor); Candidate && Groups.Contains(Candidate->GetSelectionGroupKey()))
			{
				Actors.Add(Actor);
			}
		}
	}
	ApplySelectionActors(Actors);
}

void ARTSPlayerController::ApplySelectionActors(const TArray<AActor*>& Actors)
{
	if (bAttackMovePending)
	{
		bAttackMovePending = false;
		UE_LOG(LogRTSInput, Display, TEXT("RTSP2 AttackMoveCancel reason=SelectionChanged"));
	}
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (AActor* Actor = Weak.Get()) { UnbindSelectionActor(*Actor); }
	}
	SelectedActors.Reset();
	TSet<FName> Members;
	for (AActor* Actor : Actors)
	{
		const IRTSSelectable* Candidate = Eligible(Actor);
		if (!Candidate) { continue; }
		const FName Key = Candidate->GetSelectionMemberKey();
		if (Key.IsNone() || Members.Contains(Key)) { continue; }
		Members.Add(Key);
		SelectedActors.Add(Actor);
		Actor->OnDestroyed.AddUniqueDynamic(this, &ARTSPlayerController::OnSelectionActorDestroyed);
		Actor->OnEndPlay.AddUniqueDynamic(this, &ARTSPlayerController::OnSelectionActorEndPlay);
	}
}

void ARTSPlayerController::OnSelectionActorDestroyed(AActor* Actor)
{
	if (Actor)
	{
		UnbindSelectionActor(*Actor);
		SelectedActors.Remove(TWeakObjectPtr<AActor>(Actor));
	}
}

void ARTSPlayerController::OnSelectionActorEndPlay(AActor* Actor, EEndPlayReason::Type /*Reason*/)
{
	OnSelectionActorDestroyed(Actor);
}

void ARTSPlayerController::DrawSelection(AHUD& HUD) const
{
	TSet<FName> Groups;
	int32 Members = 0;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (AActor* Actor = Weak.Get(); const IRTSSelectable* Candidate = Eligible(Actor))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
			++Members;
			RTSSelectionHUD::DrawRing(HUD, *this, *Actor);
		}
	}
	if (bSelecting && bMarquee && !IsPaused())
	{
		RTSSelectionHUD::DrawMarquee(HUD, MarqueeBox(SelectionStart, SelectionEnd));
	}
	int32 Width = 0, Height = 0;
	GetViewportSize(Width, Height);
	RTSSelectionHUD::DrawCount(HUD, Groups.Num(), Members, Height);
}

void ARTSPlayerController::IssueOrder()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		bAttackMovePending = false;
		return;
	}
	FVector2D Cursor;
	if (!ReadSelectionCursor(Cursor))
	{
		return;
	}

	const auto Reject = [this, &Cursor](const FString& Reason, bool bHasWorld = false, const FVector& WorldLocation = FVector::ZeroVector)
	{
		AddOrderMarker(WorldLocation, bHasWorld, Cursor, false, FString());
		SetOrderNotice(Reason, false, false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSOrder rejected Cursor=%s Reason=%s"), *Cursor.ToString(), *Reason);
		LogP2(FString::Printf(TEXT("Order rejected Cursor=%s Reason=%s"), *Cursor.ToString(), *Reason));
	};

	// Right-click while A attack-move is armed always cancels first, even on the map title/frame.
	if (bAttackMovePending)
	{
		CancelAttackMoveMode(TEXT("已取消攻击移动"), true);
		LogP2(FString::Printf(TEXT("AttackMoveCancel reason=RightClick Cursor=%s"), *Cursor.ToString()));
		return;
	}
	const auto MapHit = RTSSelectionHUD::HitTacticalMap(*this, Cursor);
	if (MapHit == RTSSelectionHUD::EMapHit::Frame) { return; }

	if (IsPaused() || World->IsPaused())
	{
		Reject(TEXT("已暂停 · 无法下达指令"));
		return;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing)
	{
		Reject(TEXT("战斗已结束 · 无法下达指令"));
		return;
	}

	TSet<FName> Groups;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
		}
	}
	if (Groups.IsEmpty())
	{
		Reject(TEXT("未选中队伍 · 请先左键选择"));
		return;
	}

	const bool bQueueRequested = IsInputKeyDown(EKeys::LeftShift) || IsInputKeyDown(EKeys::RightShift);
	FName TargetKey = NAME_None;
	FVector TargetLocation = FVector::ZeroVector;
	if (MapHit == RTSSelectionHUD::EMapHit::Outside && FindPriorityTargetAtCursor(Cursor, TargetKey, TargetLocation))
	{
		TArray<FName> TargetGroups = Groups.Array();
		TargetGroups.Sort(FNameLexicalLess());
		IssueAttackOrder(Cursor, TargetGroups, TargetKey, TargetLocation, bQueueRequested);
		return;
	}

	FVector Destination = FVector::ZeroVector;
	FVector HitLocation = FVector::ZeroVector;
	if (!TraceOrderGround(Cursor, Destination, HitLocation))
	{
		Reject(TEXT("落点无效 · 请点击可站立的地面"));
		return;
	}

	URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!System)
	{
		Reject(TEXT("移动子系统不可用"), true, Destination);
		return;
	}

	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::Move;
	Order.Source = ERTSSquadOrderSource::Player;
	Order.Destination = Destination;
	Order.Formation = static_cast<ERTSFormation>(FMath::Clamp<int32>(FormationIndex, 0, 3));
	Order.bInterruptible = true;
	Order.bQueue = bQueueRequested;

	TArray<FName> SortedGroups = Groups.Array();
	SortedGroups.Sort(FNameLexicalLess());
	int32 AcceptedCount = 0;
	int32 ImmediateCount = 0;
	int32 QueuedCount = 0;
	int32 ReplacedCount = 0;
	int32 FailedCount = 0;
	FString FailureReason;
	SubmitOrderBatch(*System, SortedGroups, Order, AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, FailureReason);

	if (AcceptedCount > 0)
	{
		FString Label;
		FString Notice;
		if (FailedCount == 0)
		{
			if (QueuedCount == AcceptedCount)
			{
				Label = FString::Printf(TEXT("追加 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已追加 · %d 队进入队列"), AcceptedCount);
			}
			else if (QueuedCount > 0)
			{
				Label = FString::Printf(TEXT("移动 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已接收 · %d 队（%d 队立即，%d 队排队）"), AcceptedCount, ImmediateCount, QueuedCount);
			}
			else if (ReplacedCount >= AcceptedCount)
			{
				Label = FString::Printf(TEXT("改令 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("改令已生效 · %d 队替换原指令"), AcceptedCount);
			}
			else if (ReplacedCount > 0)
			{
				Label = FString::Printf(TEXT("移动 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("指令已下达 · %d 队（%d 队改令）"), AcceptedCount, ReplacedCount);
			}
			else if (bQueueRequested)
			{
				Label = FString::Printf(TEXT("追加 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已接收 · %d 队（当前空闲，直接出发）"), AcceptedCount);
			}
			else
			{
				Label = FString::Printf(TEXT("移动 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("移动指令已下达 · %d 队"), AcceptedCount);
			}
		}
		else
		{
			Label = FString::Printf(TEXT("移动 · %d 队"), AcceptedCount);
			Notice = FString::Printf(TEXT("已接收 %d 队 · %d 队拒绝：%s"), AcceptedCount, FailedCount, *FailureReason);
		}
		AddOrderMarker(Destination, true, Cursor, true, Label);
		SetOrderNotice(Notice, FailedCount == 0, FailedCount > 0);
		UE_LOG(LogRTSInput, Display, TEXT("RTSOrder issued Cursor=%s Dest=%s Formation=%d QueueReq=%d Groups=%d Accepted=%d Immediate=%d Queued=%d Replaced=%d Failed=%d Reason=%s"),
			*Cursor.ToString(), *Destination.ToString(), int32(Order.Formation), bQueueRequested ? 1 : 0, SortedGroups.Num(), AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, *FailureReason);
		LogP2(FString::Printf(TEXT("Move issued Cursor=%s Dest=(%.0f,%.0f) Queue=%d Groups=%d Accepted=%d Immediate=%d Queued=%d Replaced=%d Failed=%d Reason=%s"),
			*Cursor.ToString(), Destination.X, Destination.Y, bQueueRequested ? 1 : 0, SortedGroups.Num(), AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, *FailureReason));
	}
	else
	{
		Reject(FString::Printf(TEXT("%s · %s"), bQueueRequested ? TEXT("无法追加") : TEXT("无法下达"), *FailureReason), true, Destination);
	}
}

void ARTSPlayerController::LogP2(const FString& Message) const
{
	UE_LOG(LogRTSInput, Display, TEXT("[RTSP2] %s"), *Message);
#if !UE_BUILD_SHIPPING
	UKismetSystemLibrary::PrintString(const_cast<ARTSPlayerController*>(this), FString::Printf(TEXT("[RTSP2] %s"), *Message), false, true);
#endif
}

void ARTSPlayerController::FinalizeARelease()
{
	if (IsCampaignInputBlocked())
	{
		bAKeyDown = false;
		return;
	}
	if (!bAKeyDown)
	{
		return;
	}
	bAKeyDown = false;
	const double HeldSeconds = FPlatformTime::Seconds() - AKeyPressRealTime;
	if (HeldSeconds <= AttackMoveTapMaxSeconds)
	{
		TryArmAttackMove();
	}
	else
	{
		LogP2(FString::Printf(TEXT("AttackMoveTap skip reason=LongPress held=%.3fs threshold=%.2fs"), HeldSeconds, AttackMoveTapMaxSeconds));
	}
}

void ARTSPlayerController::TryArmAttackMove()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (IsPaused() || World->IsPaused())
	{
		SetOrderNotice(TEXT("已暂停 · 无法攻击移动"), false);
		LogP2(TEXT("AttackMoveArm rejected reason=Paused"));
		return;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing)
	{
		SetOrderNotice(TEXT("战斗已结束 · 无法攻击移动"), false);
		LogP2(TEXT("AttackMoveArm rejected reason=Terminal"));
		return;
	}
	TSet<FName> Groups;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
		}
	}
	if (Groups.IsEmpty())
	{
		SetOrderNotice(TEXT("未选中队伍 · 请先左键选择"), false);
		LogP2(TEXT("AttackMoveArm rejected reason=NoSelection"));
		return;
	}
	bAttackMovePending = true;
	AttackMoveArmedRealTime = FPlatformTime::Seconds();
	SetOrderNotice(TEXT("攻击移动待命 · 左键地面目标 · 右键取消"), true);
	LogP2(FString::Printf(TEXT("AttackMoveArm groups=%d"), Groups.Num()));
}

void ARTSPlayerController::CancelAttackMoveMode(const FString& NoticeText, bool bShowNotice)
{
	if (!bAttackMovePending)
	{
		return;
	}
	bAttackMovePending = false;
	if (bShowNotice && !NoticeText.IsEmpty())
	{
		SetOrderNotice(NoticeText, true);
	}
}

void ARTSPlayerController::IssueAttackMoveOrder()
{
	bAttackMovePending = false;
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	FVector2D Cursor;
	if (!ReadSelectionCursor(Cursor))
	{
		SetOrderNotice(TEXT("攻击移动无效 · 无法读取光标"), false);
		LogP2(TEXT("AttackMove rejected reason=NoCursor"));
		return;
	}
	const auto Reject = [this, &Cursor](const FString& Reason, bool bHasWorld = false, const FVector& WorldLocation = FVector::ZeroVector)
	{
		AddOrderMarker(WorldLocation, bHasWorld, Cursor, false, FString());
		SetOrderNotice(Reason, false, false);
		LogP2(FString::Printf(TEXT("AttackMove rejected Cursor=%s Reason=%s"), *Cursor.ToString(), *Reason));
	};
	if (IsPaused() || World->IsPaused())
	{
		Reject(TEXT("已暂停 · 无法攻击移动"));
		return;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing)
	{
		Reject(TEXT("战斗已结束 · 无法攻击移动"));
		return;
	}
	TSet<FName> Groups;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
		}
	}
	if (Groups.IsEmpty())
	{
		Reject(TEXT("未选中队伍 · 请先左键选择"));
		return;
	}
	FVector Destination = FVector::ZeroVector;
	FVector HitLocation = FVector::ZeroVector;
	if (!TraceOrderGround(Cursor, Destination, HitLocation))
	{
		Reject(TEXT("攻击移动无效 · 请点击可站立的地面"));
		return;
	}
	URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!System)
	{
		Reject(TEXT("移动子系统不可用"), true, Destination);
		return;
	}
	const bool bQueueRequested = IsInputKeyDown(EKeys::LeftShift) || IsInputKeyDown(EKeys::RightShift);
	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::AttackMove;
	Order.Source = ERTSSquadOrderSource::Player;
	Order.Destination = Destination;
	Order.Formation = static_cast<ERTSFormation>(FMath::Clamp<int32>(FormationIndex, 0, 3));
	Order.bInterruptible = true;
	Order.bQueue = bQueueRequested;
	TArray<FName> SortedGroups = Groups.Array();
	SortedGroups.Sort(FNameLexicalLess());
	int32 AcceptedCount = 0, ImmediateCount = 0, QueuedCount = 0, ReplacedCount = 0, FailedCount = 0;
	FString FailureReason;
	SubmitOrderBatch(*System, SortedGroups, Order, AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, FailureReason);
	if (AcceptedCount > 0)
	{
		FString Label;
		FString Notice;
		if (FailedCount == 0)
		{
			if (QueuedCount == AcceptedCount)
			{
				Label = FString::Printf(TEXT("追加 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已追加攻击移动 · %d 队进入队列"), AcceptedCount);
			}
			else if (QueuedCount > 0)
			{
				Label = FString::Printf(TEXT("攻击移动 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已接收 · %d 队（%d 队立即，%d 队排队）"), AcceptedCount, ImmediateCount, QueuedCount);
			}
			else if (ReplacedCount >= AcceptedCount)
			{
				Label = FString::Printf(TEXT("改令 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("改令已生效 · %d 队替换为攻击移动"), AcceptedCount);
			}
			else if (ReplacedCount > 0)
			{
				Label = FString::Printf(TEXT("攻击移动 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("攻击移动已下达 · %d 队（%d 队改令）"), AcceptedCount, ReplacedCount);
			}
			else if (bQueueRequested)
			{
				Label = FString::Printf(TEXT("追加 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已接收 · %d 队（当前空闲，直接出发）"), AcceptedCount);
			}
			else
			{
				Label = FString::Printf(TEXT("攻击移动 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("攻击移动已下达 · %d 队"), AcceptedCount);
			}
		}
		else
		{
			Label = FString::Printf(TEXT("攻击移动 · %d 队"), AcceptedCount);
			Notice = FString::Printf(TEXT("已接收 %d 队 · %d 队拒绝：%s"), AcceptedCount, FailedCount, *FailureReason);
		}
		AddOrderMarker(Destination, true, Cursor, true, Label);
		SetOrderNotice(Notice, FailedCount == 0, FailedCount > 0);
		LogP2(FString::Printf(TEXT("AttackMove issued Cursor=%s Dest=(%.0f,%.0f) Queue=%d Groups=%d Accepted=%d Immediate=%d Queued=%d Replaced=%d Failed=%d Reason=%s"),
			*Cursor.ToString(), Destination.X, Destination.Y, bQueueRequested ? 1 : 0, SortedGroups.Num(), AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, *FailureReason));
	}
	else
	{
		Reject(FString::Printf(TEXT("%s · %s"), bQueueRequested ? TEXT("无法追加") : TEXT("无法下达"), *FailureReason), true, Destination);
	}
}

bool ARTSPlayerController::FindPriorityTargetAtCursor(const FVector2D& Cursor, FName& OutTargetKey, FVector& OutTargetLocation) const
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return false;
	}
	FHitResult Hit;
	// Nearest Visibility blocker only: a wall in front of the unit prevents target picking.
	if (!GetHitResultAtScreenPosition(Cursor, ECC_Visibility, true, Hit))
	{
		return false;
	}
	const ARTSSelectionMember* Member = Cast<ARTSSelectionMember>(Hit.GetActor());
	if (!Member || !Member->IsCombatMember() || Member->GetCombatFaction() != ERTSCombatFaction::Enemy)
	{
		return false;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return false;
	}
	const FName MemberKey = Member->GetSelectionMemberKey();
	// Hidden targets are not priority-pickable and their live coordinates are never read.
	if (Member->IsCombatFogHidden() || (Simulation->IsFogOfWarActive() && !Simulation->VisibleTo(ERTSCombatFaction::Friendly, MemberKey)))
	{
		return false;
	}
	ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
	FName GroupKey = NAME_None;
	bool bAlive = false;
	FVector Location = FVector::ZeroVector;
	if (!Simulation->GetUnitInfo(MemberKey, Faction, GroupKey, bAlive, Location) || !bAlive || Faction != ERTSCombatFaction::Enemy)
	{
		return false;
	}
	OutTargetKey = MemberKey;
	OutTargetLocation = Location;
	return true;
}

void ARTSPlayerController::IssueAttackOrder(const FVector2D& Cursor, const TArray<FName>& SortedGroups, FName TargetKey, const FVector& TargetLocation, bool bQueueRequested)
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	const FString TargetLabel = ShortUnitLabel(TargetKey);
	const auto Reject = [this, &Cursor, &TargetKey](const FString& Reason)
	{
		AddOrderMarker(FVector::ZeroVector, false, Cursor, false, FString());
		SetOrderNotice(Reason, false, false);
		LogP2(FString::Printf(TEXT("AttackTarget rejected Cursor=%s Target=%s Reason=%s"), *Cursor.ToString(), *TargetKey.ToString(), *Reason));
	};
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	ERTSCombatFaction TargetFaction = ERTSCombatFaction::Friendly;
	FName TargetGroup = NAME_None;
	bool bAlive = false;
	FVector TargetPos = FVector::ZeroVector;
	if (!Simulation || !Simulation->IsScenarioStarted() || !Simulation->GetUnitInfo(TargetKey, TargetFaction, TargetGroup, bAlive, TargetPos) || !bAlive || TargetFaction != ERTSCombatFaction::Enemy)
	{
		Reject(TEXT("目标无效 · 请点击存活的敌方单位"));
		return;
	}
	if (Simulation->IsFogOfWarActive() && !Simulation->VisibleTo(ERTSCombatFaction::Friendly, TargetKey))
	{
		Reject(TEXT("目标已失效 · 目标不可见"));
		return;
	}
	for (FName Group : SortedGroups)
	{
		ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
		if (!Simulation->GetGroupFaction(Group, Faction) || Faction != ERTSCombatFaction::Friendly)
		{
			Reject(TEXT("无效友方小队 · 无法指定目标"));
			return;
		}
	}
	URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!System)
	{
		Reject(TEXT("移动子系统不可用"));
		return;
	}
	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::Attack;
	Order.Source = ERTSSquadOrderSource::Player;
	Order.Destination = TargetPos;
	Order.TargetUnitKey = TargetKey;
	Order.Formation = static_cast<ERTSFormation>(FMath::Clamp<int32>(FormationIndex, 0, 3));
	Order.bInterruptible = true;
	Order.bQueue = bQueueRequested;
	int32 AcceptedCount = 0, ImmediateCount = 0, QueuedCount = 0, ReplacedCount = 0, FailedCount = 0;
	FString FailureReason;
	SubmitOrderBatch(*System, SortedGroups, Order, AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, FailureReason);
	if (AcceptedCount > 0)
	{
		FString Label;
		FString Notice;
		if (FailedCount == 0)
		{
			if (QueuedCount == AcceptedCount)
			{
				Label = FString::Printf(TEXT("追加攻击 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已追加攻击 · %d 队（目标 %s）"), AcceptedCount, *TargetLabel);
			}
			else if (QueuedCount > 0)
			{
				Label = FString::Printf(TEXT("攻击 %s · %d 队"), *TargetLabel, AcceptedCount);
				Notice = FString::Printf(TEXT("已接收 · %d 队（%d 队立即，%d 队排队）· 目标 %s"), AcceptedCount, ImmediateCount, QueuedCount, *TargetLabel);
			}
			else if (ReplacedCount >= AcceptedCount)
			{
				Label = FString::Printf(TEXT("攻击 %s · %d 队"), *TargetLabel, AcceptedCount);
				Notice = FString::Printf(TEXT("改令已生效 · %d 队攻击 %s"), AcceptedCount, *TargetLabel);
			}
			else if (ReplacedCount > 0)
			{
				Label = FString::Printf(TEXT("攻击 %s · %d 队"), *TargetLabel, AcceptedCount);
				Notice = FString::Printf(TEXT("攻击指令已下达 · %d 队（%d 队改令）· 目标 %s"), AcceptedCount, ReplacedCount, *TargetLabel);
			}
			else if (bQueueRequested)
			{
				Label = FString::Printf(TEXT("追加攻击 · %d 队"), AcceptedCount);
				Notice = FString::Printf(TEXT("已接收 · %d 队（当前空闲，直接出击）· 目标 %s"), AcceptedCount, *TargetLabel);
			}
			else
			{
				Label = FString::Printf(TEXT("攻击 %s · %d 队"), *TargetLabel, AcceptedCount);
				Notice = FString::Printf(TEXT("优先攻击已下达 · %d 队 · 目标 %s"), AcceptedCount, *TargetLabel);
			}
		}
		else
		{
			Label = FString::Printf(TEXT("攻击 %s · %d 队"), *TargetLabel, AcceptedCount);
			Notice = FString::Printf(TEXT("已接收 %d 队 · %d 队拒绝：%s"), AcceptedCount, FailedCount, *FailureReason);
		}
		AddOrderMarker(TargetPos, true, Cursor, true, Label);
		SetOrderNotice(Notice, FailedCount == 0, FailedCount > 0);
		LogP2(FString::Printf(TEXT("AttackTarget issued Cursor=%s Target=%s Pos=(%.0f,%.0f) Queue=%d Groups=%d Accepted=%d Immediate=%d Queued=%d Replaced=%d Failed=%d Reason=%s"),
			*Cursor.ToString(), *TargetKey.ToString(), TargetPos.X, TargetPos.Y, bQueueRequested ? 1 : 0, SortedGroups.Num(), AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, *FailureReason));
	}
	else
	{
		Reject(FString::Printf(TEXT("%s · %s"), bQueueRequested ? TEXT("无法追加") : TEXT("无法下达"), *FailureReason));
	}
}

bool ARTSPlayerController::TraceOrderGround(const FVector2D& Cursor, FVector& OutDestination, FVector& OutHitLocation) const
{
	UWorld* World = GetWorld();
	FVector RayOrigin = FVector::ZeroVector;
	FVector RayDirection = FVector::ZeroVector;
	if (!World) { return false; }
	FVector2D Ground;
	const auto MapHit = RTSSelectionHUD::HitTacticalMap(*this, Cursor, &Ground);
	if (MapHit == RTSSelectionHUD::EMapHit::Frame) { return false; }
	if (MapHit == RTSSelectionHUD::EMapHit::Ground)
	{
		// Map orders are terrain-only, including clicks on contacts and last-seen markers.
		RayOrigin = FVector(Ground.X, Ground.Y, 30000.0);
		RayDirection = FVector(0.0, 0.0, -1.0);
	}
	else if (!DeprojectScreenPositionToWorld(Cursor.X, Cursor.Y, RayOrigin, RayDirection))
	{
		return false;
	}
	FHitResult Hit;
	// WorldStatic excludes member click capsules (WorldDynamic) while terrain, buildings and walls still block.
	const FCollisionQueryParams Params(SCENE_QUERY_STAT(RTSOrderGround), false);
	if (!World->LineTraceSingleByObjectType(Hit, RayOrigin, RayOrigin + RayDirection * 60000.0,
		FCollisionObjectQueryParams(ECC_WorldStatic), Params))
	{
		return false;
	}
	OutHitLocation = Hit.ImpactPoint;
	if (Hit.ImpactNormal.Z < 0.7)
	{
		return false;
	}
	OutDestination = Hit.ImpactPoint;
	return true;
}

void ARTSPlayerController::AddOrderMarker(const FVector& WorldLocation, bool bHasWorld, const FVector2D& ScreenLocation, bool bValid, const FString& Label) const
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	while (OrderMarkers.Num() >= 12)
	{
		OrderMarkers.RemoveAt(0);
	}
	FOrderMarker Marker;
	Marker.WorldLocation = WorldLocation;
	Marker.bHasWorldLocation = bHasWorld;
	Marker.ScreenLocation = ScreenLocation;
	Marker.bValid = bValid;
	Marker.StartTime = World->GetRealTimeSeconds();
	Marker.Duration = bValid ? 2.8 : 1.8;
	Marker.Label = Label;
	OrderMarkers.Add(Marker);
}

void ARTSPlayerController::SetOrderNotice(const FString& Text, bool bValid, bool bPartial) const
{
	UWorld* World = GetWorld();
	OrderNotice.Text = Text;
	OrderNotice.bValid = bValid;
	OrderNotice.bPartial = bPartial;
	OrderNotice.StartTime = World ? World->GetRealTimeSeconds() : 0.0;
	OrderNotice.Duration = bValid ? 2.8 : 2.4;
}

void ARTSPlayerController::DrawOrderHUD(AHUD& HUD) const
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	const double Now = World->GetRealTimeSeconds();
	OrderMarkers.RemoveAll([Now](const FOrderMarker& Marker)
	{
		return Now - Marker.StartTime >= Marker.Duration;
	});
	for (const FOrderMarker& Marker : OrderMarkers)
	{
		const float Age = static_cast<float>(FMath::Max(0.0, Now - Marker.StartTime));
		const float FadeStart = static_cast<float>(Marker.Duration) - 0.55f;
		const float Alpha = Age > FadeStart ? FMath::Clamp((static_cast<float>(Marker.Duration) - Age) / 0.55f, 0.0f, 1.0f) : 1.0f;
		if (Marker.bValid)
		{
			RTSSelectionHUD::DrawOrderMarker(HUD, *this, Marker.WorldLocation, Alpha, Age, Marker.Label);
		}
		else
		{
			FVector2D Pixel = Marker.ScreenLocation;
			if (!Marker.bHasWorldLocation || ProjectWorldLocationToScreen(Marker.WorldLocation, Pixel))
			{
				RTSSelectionHUD::DrawInvalidMarker(HUD, Pixel, Alpha, Age);
			}
		}
	}
	const float NoticeAge = static_cast<float>(Now - OrderNotice.StartTime);
	if (NoticeAge >= 0.0f && NoticeAge < static_cast<float>(OrderNotice.Duration))
	{
		int32 Width = 0, Height = 0;
		GetViewportSize(Width, Height);
		const float Fade = FMath::Clamp((static_cast<float>(OrderNotice.Duration) - NoticeAge) / 0.4f, 0.0f, 1.0f);
		FLinearColor Accent = OrderNotice.bValid ? FLinearColor(0.28f, 1.0f, 0.72f) : FLinearColor(1.0f, 0.26f, 0.20f);
		if (OrderNotice.bPartial)
		{
			Accent = FLinearColor(1.0f, 0.66f, 0.18f);
		}
		RTSSelectionHUD::DrawOrderNotice(HUD, OrderNotice.Text, Accent, Fade, Width, Height);
	}
}

FString ARTSPlayerController::FormationName() const
{
	switch (static_cast<ERTSFormation>(FormationIndex & 3))
	{
	case ERTSFormation::Line: return TEXT("横队");
	case ERTSFormation::Column: return TEXT("纵队");
	case ERTSFormation::Loose: return TEXT("疏开");
	default: return TEXT("紧凑");
	}
}

void ARTSPlayerController::CycleFormation()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (IsPaused() || World->IsPaused())
	{
		SetOrderNotice(TEXT("已暂停 · 无法切换队形"), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSFormation rejected Reason=Paused"));
		return;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing)
	{
		SetOrderNotice(TEXT("战斗已结束 · 无法切换队形"), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSFormation rejected Reason=Terminal"));
		return;
	}
	FormationIndex = (FormationIndex + 1) & 3;
	const FString Name = FormationName();
	SetOrderNotice(FString::Printf(TEXT("队形已切换 · %s（下次移动生效）"), *Name), true);
	UE_LOG(LogRTSInput, Display, TEXT("RTSFormation index=%d name=%s"), int32(FormationIndex), *Name);
}

void ARTSPlayerController::StopSelectedOrders()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (IsPaused() || World->IsPaused())
	{
		SetOrderNotice(TEXT("已暂停 · 无法解除或停止"), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSStop rejected Reason=Paused"));
		LogP2(TEXT("Cancel rejected reason=Paused"));
		return;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing)
	{
		SetOrderNotice(TEXT("战斗已结束 · 无法停令"), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSStop rejected Reason=Terminal"));
		LogP2(TEXT("Cancel rejected reason=Terminal"));
		return;
	}

	TSet<FName> Groups;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
		}
	}
	if (Groups.IsEmpty())
	{
		SetOrderNotice(TEXT("未选中队伍 · 请先左键选择"), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSStop rejected Reason=NoSelection"));
		LogP2(TEXT("Cancel rejected reason=NoSelection"));
		return;
	}

	URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!System)
	{
		SetOrderNotice(TEXT("停止被拒绝 · 移动子系统不可用"), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSStop rejected Reason=NoSubsystem"));
		return;
	}

	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::Stop;
	Order.Source = ERTSSquadOrderSource::Player;
	Order.Formation = static_cast<ERTSFormation>(FormationIndex & 3);
	Order.bInterruptible = true;
	Order.bQueue = false;

	TArray<FName> SortedGroups = Groups.Array();
	SortedGroups.Sort(FNameLexicalLess());
	bool bWasHolding = false;
	for (FName Group : SortedGroups)
	{
		if (System->GetQueueSnapshot(Group).bHolding)
		{
			bWasHolding = true;
			break;
		}
	}
	int32 StoppedCount = 0;
	int32 FailedCount = 0;
	FString FailureReason;
	for (FName Group : SortedGroups)
	{
		FRTSSquadOrder Request = Order;
		Request.Sequence = 0;
		const FRTSSquadFeedback Feedback = System->SubmitOrder(Group, Request);
		if (Feedback.Result == ERTSSquadOrderResult::Stopped)
		{
			++StoppedCount;
		}
		else
		{
			++FailedCount;
			if (FailureReason.IsEmpty())
			{
				FailureReason = OrderResultText(Feedback.Result);
			}
		}
	}

	if (StoppedCount > 0)
	{
		if (FailedCount == 0)
		{
			SetOrderNotice(bWasHolding
				? FString::Printf(TEXT("已解除保持 · %d 队 · 队列已清空"), StoppedCount)
				: FString::Printf(TEXT("已停止 · %d 队 · 队列已清空"), StoppedCount), true);
		}
		else
		{
			SetOrderNotice(FString::Printf(TEXT("已停止 %d 队 · %d 队拒绝：%s"), StoppedCount, FailedCount, *FailureReason), false, true);
		}
	}
	else
	{
		SetOrderNotice(FString::Printf(TEXT("%s被拒绝 · %s"), bWasHolding ? TEXT("解除") : TEXT("停止"), *FailureReason), false);
	}
	UE_LOG(LogRTSInput, Display, TEXT("RTSStop groups=%d Stopped=%d Failed=%d Reason=%s"),
		SortedGroups.Num(), StoppedCount, FailedCount, *FailureReason);
	LogP2(FString::Printf(TEXT("%s groups=%d Stopped=%d Failed=%d Reason=%s"),
		bWasHolding ? TEXT("Cancel(HoldReleased)") : TEXT("Cancel(Stop)"), SortedGroups.Num(), StoppedCount, FailedCount, *FailureReason));
}

void ARTSPlayerController::OnHoldPositionPressed()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (IsPaused() || World->IsPaused())
	{
		SetOrderNotice(TEXT("已暂停 · 无法保持原地"), false);
		LogP2(TEXT("Hold rejected reason=Paused"));
		return;
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted() && Simulation->GetOutcome() != ERTSCombatOutcome::Ongoing)
	{
		SetOrderNotice(TEXT("战斗已结束 · 无法保持原地"), false);
		LogP2(TEXT("Hold rejected reason=Terminal"));
		return;
	}
	TSet<FName> Groups;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
		}
	}
	if (Groups.IsEmpty())
	{
		SetOrderNotice(TEXT("未选中队伍 · 请先左键选择"), false);
		LogP2(TEXT("Hold rejected reason=NoSelection"));
		return;
	}
	URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!System)
	{
		SetOrderNotice(TEXT("无法保持原地 · 移动子系统不可用"), false);
		LogP2(TEXT("Hold rejected reason=NoSubsystem"));
		return;
	}
	const bool bQueueRequested = IsInputKeyDown(EKeys::LeftShift) || IsInputKeyDown(EKeys::RightShift);
	FRTSSquadOrder Order;
	Order.Type = ERTSSquadOrderType::HoldPosition;
	Order.Source = ERTSSquadOrderSource::Player;
	Order.Formation = static_cast<ERTSFormation>(FMath::Clamp<int32>(FormationIndex, 0, 3));
	Order.bInterruptible = true;
	Order.bQueue = bQueueRequested;
	TArray<FName> SortedGroups = Groups.Array();
	SortedGroups.Sort(FNameLexicalLess());
	int32 AcceptedCount = 0, ImmediateCount = 0, QueuedCount = 0, ReplacedCount = 0, FailedCount = 0;
	FString FailureReason;
	SubmitOrderBatch(*System, SortedGroups, Order, AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, FailureReason);
	if (AcceptedCount > 0)
	{
		FString Notice;
		if (FailedCount == 0)
		{
			if (QueuedCount == AcceptedCount)
			{
				Notice = FString::Printf(TEXT("已追加保持 · %d 队进入队列"), AcceptedCount);
			}
			else if (QueuedCount > 0)
			{
				Notice = FString::Printf(TEXT("已接收 · %d 队（%d 队保持，%d 队排队）"), AcceptedCount, ImmediateCount, QueuedCount);
			}
			else if (ReplacedCount > 0)
			{
				Notice = FString::Printf(TEXT("已保持原地 · %d 队（替换原指令 · X 解除）"), AcceptedCount);
			}
			else if (bQueueRequested)
			{
				Notice = FString::Printf(TEXT("已接收 · %d 队（当前空闲，直接保持 · X 解除）"), AcceptedCount);
			}
			else
			{
				Notice = FString::Printf(TEXT("已保持原地 · %d 队 · 按 X 解除"), AcceptedCount);
			}
		}
		else
		{
			Notice = FString::Printf(TEXT("已保持 %d 队 · %d 队拒绝：%s"), AcceptedCount, FailedCount, *FailureReason);
		}
		SetOrderNotice(Notice, FailedCount == 0, FailedCount > 0);
		FVector MarkerLocation = FVector::ZeroVector;
		int32 MarkerCount = 0;
		if (const TArray<FRTSSquadMemberState> Members = System->GetMembers(SortedGroups[0]); Members.Num() > 0)
		{
			for (const FRTSSquadMemberState& Member : Members)
			{
				if (const AActor* Actor = Member.Actor.Get())
				{
					MarkerLocation += Actor->GetActorLocation();
					++MarkerCount;
				}
			}
		}
		if (MarkerCount > 0)
		{
			MarkerLocation /= static_cast<double>(MarkerCount);
			AddOrderMarker(MarkerLocation, true, FVector2D::ZeroVector, true, FString::Printf(TEXT("保持 · %d 队"), AcceptedCount));
		}
		LogP2(FString::Printf(TEXT("Hold issued Queue=%d Groups=%d Accepted=%d Immediate=%d Queued=%d Replaced=%d Failed=%d Reason=%s"),
			bQueueRequested ? 1 : 0, SortedGroups.Num(), AcceptedCount, ImmediateCount, QueuedCount, ReplacedCount, FailedCount, *FailureReason));
	}
	else
	{
		SetOrderNotice(FString::Printf(TEXT("%s · %s"), bQueueRequested ? TEXT("无法追加保持") : TEXT("无法保持原地"), *FailureReason), false);
		LogP2(FString::Printf(TEXT("Hold rejected Queue=%d Groups=%d Failed=%d Reason=%s"), bQueueRequested ? 1 : 0, SortedGroups.Num(), FailedCount, *FailureReason));
	}
}

void ARTSPlayerController::OnGarrisonTogglePressed()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return;
	}
	const FRTSGarrisonSnapshot Garrison = Simulation->GetGarrisonSnapshot();
	const FRTSCombatSnapshot Combat = Simulation->GetSnapshot();
	// Other modes/maps leave B completely untouched.
	if (!Garrison.bEnabled || !Combat.bCampaignEnabled)
	{
		return;
	}
	const auto Report = [this](const FString& Notice, bool bValid, const FString& Log)
	{
		SetOrderNotice(Notice, bValid, false);
		UE_LOG(LogRTSInput, Display, TEXT("[RTSGarrisonInput] %s"), *Log);
#if !UE_BUILD_SHIPPING
		UKismetSystemLibrary::PrintString(this, FString::Printf(TEXT("[RTSGarrisonInput] %s"), *Log), false, true);
#endif
	};
	if (IsPaused() || World->IsPaused())
	{
		Report(TEXT("已暂停 · 无法进驻或撤出前哨站"), false, TEXT("result=rejected reason=Paused"));
		return;
	}
	if (Combat.bCampaignBriefing || Combat.CampaignPhase == ERTSCampaignPhase::Briefing)
	{
		Report(TEXT("简报阶段 · 无法进驻或撤出前哨站"), false, TEXT("result=rejected reason=Briefing"));
		return;
	}
	if (Combat.Outcome != ERTSCombatOutcome::Ongoing || Combat.CampaignPhase == ERTSCampaignPhase::Resolved)
	{
		Report(TEXT("战斗已结束 · 无法进驻或撤出前哨站"), false, TEXT("result=rejected reason=Terminal"));
		return;
	}
	TArray<FName> SelectedGroups;
	CollectSelectedCombatGroups(SelectedGroups);
	if (SelectedGroups.IsEmpty())
	{
		Report(TEXT("未选中队伍 · 请先左键选择一支友方小队"), false, TEXT("result=rejected reason=NoSelection"));
		return;
	}
	if (SelectedGroups.Num() > 1)
	{
		Report(FString::Printf(TEXT("已选 %d 支队伍 · 请只选中一支友队后再按 B"), SelectedGroups.Num()), false,
			FString::Printf(TEXT("result=rejected reason=MultiSelect groups=%d"), SelectedGroups.Num()));
		return;
	}
	const FName Group = SelectedGroups[0];
	ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
	if (!Simulation->GetGroupFaction(Group, Faction) || Faction != ERTSCombatFaction::Friendly)
	{
		Report(TEXT("仅友方小队可进驻前哨站"), false, FString::Printf(TEXT("result=rejected reason=NotFriendly group=%s"), *Group.ToString()));
		return;
	}
	const FRTSCombatSquadSnapshot* Squad = nullptr;
	for (const FRTSCombatSquadSnapshot& Entry : Combat.Squads)
	{
		if (Entry.GroupKey == Group)
		{
			Squad = &Entry;
			break;
		}
	}
	if (!Squad || Squad->Faction != ERTSCombatFaction::Friendly)
	{
		Report(TEXT("未选中有效友队 · 请先左键选择友方小队"), false, FString::Printf(TEXT("result=rejected reason=NoFriendlySelection group=%s"), *Group.ToString()));
		return;
	}
	if (Squad->AliveCount <= 0)
	{
		Report(TEXT("所选小队已无存活成员"), false, FString::Printf(TEXT("result=rejected reason=Empty group=%s"), *Group.ToString()));
		return;
	}
	if (Squad->bRetreating)
	{
		Report(TEXT("队伍正在撤退 · 暂不可进驻或撤出前哨站"), false, FString::Printf(TEXT("result=rejected reason=Retreating group=%s"), *Group.ToString()));
		return;
	}
	FString BackendNotice;
	const bool bResult = Simulation->ToggleGarrison(Group, BackendNotice);
	if (BackendNotice.IsEmpty())
	{
		BackendNotice = bResult ? TEXT("前哨站指令已下达") : TEXT("前哨站指令被拒绝");
	}
	const FRTSGarrisonSnapshot After = Simulation->GetGarrisonSnapshot();
	const FString Detail = FString::Printf(TEXT("result=%s group=%s ok=%d entering=%d garrisoned=%d arrived=%d/%d reserved=%d owner=%s notice=%s"),
		bResult ? TEXT("issued") : TEXT("rejected"), *Group.ToString(), bResult ? 1 : 0, After.bEntering ? 1 : 0, After.bGarrisoned ? 1 : 0,
		After.ArrivedCount, After.Capacity, After.ReservedCount, RTSCaptureRules::OwnerLabel(After.Owner), *BackendNotice);
	Report(BackendNotice, bResult, Detail);
}

void ARTSPlayerController::OnSupplyReplacementPressed()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return;
	}
	const FRTSCombatSnapshot Combat = Simulation->GetSnapshot();
	const FRTSSupplySnapshot Supply = Simulation->GetSupplySnapshot();
	// Other modes/maps leave N completely untouched.
	if (!Supply.bEnabled || !Combat.bCampaignEnabled)
	{
		return;
	}
	const auto Report = [this](const FString& Notice, bool bValid, const FString& Log)
	{
		SetOrderNotice(Notice, bValid, false);
		UE_LOG(LogRTSInput, Display, TEXT("[RTSSupplyInput] %s"), *Log);
#if !UE_BUILD_SHIPPING
		UKismetSystemLibrary::PrintString(this, FString::Printf(TEXT("[RTSSupplyInput] %s"), *Log), false, true);
#endif
	};
	if (IsPaused() || World->IsPaused())
	{
		Report(TEXT("游戏已暂停 · 无法补员或增援"), false, TEXT("key=N result=rejected reason=Paused"));
		return;
	}
	if (Combat.bCampaignBriefing || Combat.CampaignPhase == ERTSCampaignPhase::Briefing || Simulation->IsCampaignBriefingFrozen())
	{
		Report(TEXT("简报阶段 · 无法补员或增援"), false, TEXT("key=N result=rejected reason=Briefing"));
		return;
	}
	if (Combat.Outcome != ERTSCombatOutcome::Ongoing || Combat.CampaignPhase == ERTSCampaignPhase::Resolved)
	{
		Report(TEXT("战斗已结束 · 无法补员或增援"), false, TEXT("key=N result=rejected reason=Terminal"));
		return;
	}
	TArray<FName> SelectedGroups;
	CollectSelectedCombatGroups(SelectedGroups);
	if (SelectedGroups.IsEmpty())
	{
		Report(TEXT("未选中队伍 · 请先选中一支友方小队后按 N 补员"), false, TEXT("key=N result=rejected reason=NoSelection"));
		return;
	}
	if (SelectedGroups.Num() > 1)
	{
		Report(FString::Printf(TEXT("已选 %d 支队伍 · 请只选中一支友方小队后再按 N 补员"), SelectedGroups.Num()), false,
			FString::Printf(TEXT("key=N result=rejected reason=MultiSelect groups=%d"), SelectedGroups.Num()));
		return;
	}
	const FName Group = SelectedGroups[0];
	ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
	if (!Simulation->GetGroupFaction(Group, Faction) || Faction != ERTSCombatFaction::Friendly)
	{
		Report(TEXT("仅蓝方队伍可补员"), false, FString::Printf(TEXT("key=N result=rejected reason=NotFriendlyGroup group=%s"), *Group.ToString()));
		return;
	}
	FString Notice;
	const bool bResult = Simulation->RequestReplacement(Group, Notice);
	if (bResult)
	{
		// Re-apply the same group selection so newly spawned replacements join the current selection.
		ApplySelection({Group});
		const FRTSSupplySnapshot After = Simulation->GetSupplySnapshot();
		const FString FinalNotice = Notice.IsEmpty() ? FString(TEXT("补员成功")) : Notice;
		Report(FinalNotice, true, FString::Printf(TEXT("key=N result=success group=%s balance=%d selected=%d notice=%s"),
			*Group.ToString(), After.Balance, SelectedActors.Num(), *FinalNotice));
		return;
	}
	const FString FinalNotice = Notice.IsEmpty() ? FString(TEXT("补员被拒绝")) : Notice;
	Report(FinalNotice, false, FString::Printf(TEXT("key=N result=rejected group=%s balance=%d notice=%s"), *Group.ToString(), Supply.Balance, *FinalNotice));
}

void ARTSPlayerController::OnSupplyReinforcementPressed()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		return;
	}
	const FRTSCombatSnapshot Combat = Simulation->GetSnapshot();
	const FRTSSupplySnapshot Supply = Simulation->GetSupplySnapshot();
	// Other modes/maps leave V completely untouched.
	if (!Supply.bEnabled || !Combat.bCampaignEnabled)
	{
		return;
	}
	const auto Report = [this](const FString& Notice, bool bValid, const FString& Log)
	{
		SetOrderNotice(Notice, bValid, false);
		UE_LOG(LogRTSInput, Display, TEXT("[RTSSupplyInput] %s"), *Log);
#if !UE_BUILD_SHIPPING
		UKismetSystemLibrary::PrintString(this, FString::Printf(TEXT("[RTSSupplyInput] %s"), *Log), false, true);
#endif
	};
	if (IsPaused() || World->IsPaused())
	{
		Report(TEXT("游戏已暂停 · 无法补员或增援"), false, TEXT("key=V result=rejected reason=Paused"));
		return;
	}
	if (Combat.bCampaignBriefing || Combat.CampaignPhase == ERTSCampaignPhase::Briefing || Simulation->IsCampaignBriefingFrozen())
	{
		Report(TEXT("简报阶段 · 无法补员或增援"), false, TEXT("key=V result=rejected reason=Briefing"));
		return;
	}
	if (Combat.Outcome != ERTSCombatOutcome::Ongoing || Combat.CampaignPhase == ERTSCampaignPhase::Resolved)
	{
		Report(TEXT("战斗已结束 · 无法补员或增援"), false, TEXT("key=V result=rejected reason=Terminal"));
		return;
	}
	FString Notice;
	const bool bResult = Simulation->RequestReinforcement(Notice);
	if (bResult)
	{
		bool bHadSelection = false;
		for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
		{
			if (Eligible(Weak.Get()))
			{
				bHadSelection = true;
				break;
			}
		}
		const FName ReinforcementGroup = Supply.ReinforcementGroupKey.IsNone() ? FName(TEXT("P02_Combat_G4")) : Supply.ReinforcementGroupKey;
		if (!bHadSelection)
		{
			ApplySelection({ReinforcementGroup});
		}
		const FRTSSupplySnapshot After = Simulation->GetSupplySnapshot();
		const FString FinalNotice = Notice.IsEmpty() ? FString(TEXT("增援已到达")) : Notice;
		Report(FinalNotice, true, FString::Printf(TEXT("key=V result=success group=%s balance=%d autoSelected=%d selected=%d notice=%s"),
			*ReinforcementGroup.ToString(), After.Balance, bHadSelection ? 0 : 1, SelectedActors.Num(), *FinalNotice));
		return;
	}
	const FString FinalNotice = Notice.IsEmpty() ? FString(TEXT("增援被拒绝")) : Notice;
	Report(FinalNotice, false, FString::Printf(TEXT("key=V result=rejected group=%s balance=%d notice=%s"),
		*Supply.ReinforcementGroupKey.ToString(), Supply.Balance, *FinalNotice));
}

void ARTSPlayerController::CycleFriendlySquad()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	if (IsPaused() || World->IsPaused())
	{
		SetOrderNotice(TEXT("已暂停 · 无法切换友方小队"), false);
		LogP2(TEXT("Tab rejected reason=Paused"));
		return;
	}
	TMap<FName, TArray<AActor*>> GroupActors;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		AActor* Actor = *It;
		if (const IRTSSelectable* Candidate = Eligible(Actor))
		{
			const FName Group = Candidate->GetSelectionGroupKey();
			if (!Group.IsNone())
			{
				GroupActors.FindOrAdd(Group).Add(Actor);
			}
		}
	}
	const URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (Simulation && Simulation->IsScenarioStarted())
	{
		for (auto It = GroupActors.CreateIterator(); It; ++It)
		{
			ERTSCombatFaction Faction = ERTSCombatFaction::Friendly;
			if (!Simulation->GetGroupFaction(It.Key(), Faction) || Faction != ERTSCombatFaction::Friendly)
			{
				It.RemoveCurrent();
			}
		}
	}
	TArray<FName> Groups;
	for (const TPair<FName, TArray<AActor*>>& Pair : GroupActors)
	{
		if (Pair.Value.Num() > 0)
		{
			Groups.Add(Pair.Key);
		}
	}
	Groups.Sort(FNameLexicalLess());
	if (Groups.IsEmpty())
	{
		SetOrderNotice(TEXT("无可用友方小队"), false);
		LogP2(TEXT("Tab rejected reason=NoFriendlySquad"));
		return;
	}
	FName AnchorGroup = NAME_None;
	TSet<FName> CurrentGroups;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			CurrentGroups.Add(Candidate->GetSelectionGroupKey());
		}
	}
	if (CurrentGroups.Num() == 1)
	{
		AnchorGroup = *CurrentGroups.CreateConstIterator();
	}
	else if (LastTabGroup != NAME_None && Groups.Contains(LastTabGroup))
	{
		AnchorGroup = LastTabGroup;
	}
	const int32 AnchorIndex = Groups.IndexOfByKey(AnchorGroup);
	const int32 NextIndex = AnchorIndex == INDEX_NONE ? 0 : (AnchorIndex + 1) % Groups.Num();
	const FName NextGroup = Groups[NextIndex];
	ApplySelection({NextGroup});
	LastTabGroup = NextGroup;
	SetOrderNotice(FString::Printf(TEXT("已切换友方小队 · %s"), *SquadNoticeName(NextGroup)), true);
	LogP2(FString::Printf(TEXT("Tab selected Groups=%d Index=%d Group=%s Selected=%d"), Groups.Num(), NextIndex + 1, *NextGroup.ToString(), SelectedActors.Num()));
}

void ARTSPlayerController::CollectSelectedCombatGroups(TArray<FName>& OutGroups) const
{
	TSet<FName> Seen;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			const FName Group = Candidate->GetSelectionGroupKey();
			if (!Group.IsNone() && !Seen.Contains(Group))
			{
				Seen.Add(Group);
				OutGroups.Add(Group);
			}
		}
	}
	OutGroups.Sort(FNameLexicalLess());
}

void ARTSPlayerController::OrderSelectedCover()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	const auto Report = [this](const FString& Notice, bool bValid, bool bPartial, const FString& Log)
	{
		SetOrderNotice(Notice, bValid, bPartial);
		UE_LOG(LogRTSInput, Display, TEXT("RTSCoverCommand %s"), *Log);
#if !UE_BUILD_SHIPPING
		UKismetSystemLibrary::PrintString(this, FString::Printf(TEXT("[RTSCoverCommand] %s"), *Log), false, true);
#endif
	};
	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		Report(TEXT("战斗未开始 · 无法找掩体"), false, false, TEXT("result=rejected reason=NotStarted"));
		return;
	}
	const FRTSCombatSnapshot Before = Simulation->GetSnapshot();
	if (IsPaused() || World->IsPaused() || Before.bPaused)
	{
		Report(TEXT("已暂停 · 无法找掩体"), false, false, TEXT("result=rejected reason=Paused"));
		return;
	}
	if (Before.Outcome != ERTSCombatOutcome::Ongoing)
	{
		Report(TEXT("战斗已结束 · 无法找掩体"), false, false, TEXT("result=rejected reason=Terminal"));
		return;
	}

	TArray<FName> SelectedGroups;
	CollectSelectedCombatGroups(SelectedGroups);
	TArray<FName> Groups;
	for (FName Group : SelectedGroups)
	{
		for (const FRTSCombatSquadSnapshot& Squad : Before.Squads)
		{
			if (Squad.GroupKey == Group && Squad.Faction == ERTSCombatFaction::Friendly)
			{
				Groups.Add(Group);
				break;
			}
		}
	}
	if (Groups.IsEmpty())
	{
		Report(TEXT("未选中有效友队 · 请先左键选择"), false, false, TEXT("result=rejected reason=NoFriendlySelection"));
		return;
	}

	int32 AcceptedCount = 0;
	int32 WaitingCount = 0;
	int32 FailedCount = 0;
	FString FailureReason;
	FString Detail;
	for (FName Group : Groups)
	{
		const FRTSCombatSquadSnapshot* SquadBefore = nullptr;
		for (const FRTSCombatSquadSnapshot& Squad : Before.Squads)
		{
			if (Squad.GroupKey == Group)
			{
				SquadBefore = &Squad;
				break;
			}
		}
		const bool bWasRetreating = (SquadBefore && SquadBefore->bRetreating)
			|| Simulation->GetGroupDoorWaitType(Group) == ERTSDoorWaitType::Retreat;
		const bool bAccepted = Simulation->TakeCover(Group, NAME_None);
		const ERTSDoorWaitType DoorWait = Simulation->GetGroupDoorWaitType(Group);
		if (DoorWait == ERTSDoorWaitType::Cover)
		{
			++WaitingCount;
		}
		else if (bAccepted)
		{
			++AcceptedCount;
		}
		else
		{
			++FailedCount;
			if (FailureReason.IsEmpty())
			{
				FailureReason = bWasRetreating ? TEXT("撤退中锁定") : TEXT("无可用掩体或无法到达");
			}
		}
		const TCHAR* GroupOutcome = DoorWait == ERTSDoorWaitType::Cover ? TEXT("waiting") : (bAccepted ? TEXT("accepted") : TEXT("rejected"));
		Detail += FString::Printf(TEXT(" %s=%s"), *Group.ToString(), GroupOutcome);
	}

	const FRTSCombatSnapshot After = Simulation->GetSnapshot();
	int32 ReservedSlots = 0;
	int32 OccupiedSlots = 0;
	int32 AcceptedSquadsWithCover = 0;
	FVector MarkerAnchor = FVector::ZeroVector;
	bool bHasMarkerAnchor = false;
	FString CoverDetail;
	for (FName Group : Groups)
	{
		for (const FRTSCombatSquadSnapshot& Squad : After.Squads)
		{
			if (Squad.GroupKey != Group)
			{
				continue;
			}
			if (Squad.bCoverReserved)
			{
				++AcceptedSquadsWithCover;
				ReservedSlots += Squad.CoverReservedSlots;
				OccupiedSlots += Squad.CoverOccupiedSlots;
				if (!bHasMarkerAnchor && !Squad.CoverAnchorLocation.IsNearlyZero())
				{
					MarkerAnchor = Squad.CoverAnchorLocation;
					bHasMarkerAnchor = true;
				}
			}
			CoverDetail += FString::Printf(TEXT(" %s[seg=%s reserved=%d protected=%d]"), *Group.ToString(), *Squad.CoverSegmentId.ToString(), Squad.CoverReservedSlots, Squad.CoverOccupiedSlots);
			break;
		}
	}

	if (AcceptedCount > 0)
	{
		FString Notice;
		if (FailedCount == 0 && WaitingCount == 0)
		{
			Notice = FString::Printf(TEXT("已找掩体 · %d 队（预订 %d 槽 · 实际受保护人数 %d）"), AcceptedCount, ReservedSlots, OccupiedSlots);
		}
		else if (FailedCount == 0)
		{
			Notice = FString::Printf(TEXT("已找掩体 %d 队 · %d 队等待前哨站门开启（开门后自动前往掩体）"), AcceptedCount, WaitingCount);
		}
		else
		{
			Notice = FString::Printf(TEXT("已找掩体 %d 队 · %d 队拒绝：%s"), AcceptedCount, FailedCount, *FailureReason);
			if (WaitingCount > 0)
			{
				Notice += FString::Printf(TEXT(" · %d 队等待前哨站门开启"), WaitingCount);
			}
		}
		Report(Notice, FailedCount == 0, FailedCount > 0 || WaitingCount > 0,
			FString::Printf(TEXT("result=issued groups=%d accepted=%d waiting=%d failed=%d reserved=%d protected=%d reason=%s%s"), Groups.Num(), AcceptedCount, WaitingCount, FailedCount, ReservedSlots, OccupiedSlots, *FailureReason, *CoverDetail));
		if (bHasMarkerAnchor && AcceptedSquadsWithCover > 0)
		{
			AddOrderMarker(MarkerAnchor, true, FVector2D::ZeroVector, true, FString::Printf(TEXT("掩体 · %d 队"), AcceptedSquadsWithCover));
		}
	}
	else if (WaitingCount > 0 && FailedCount == 0)
	{
		Report(FString::Printf(TEXT("等待前哨站门开启 · %d 队（开门后自动前往掩体）"), WaitingCount), true, false,
			FString::Printf(TEXT("result=waiting groups=%d accepted=0 waiting=%d failed=0 reason=WaitingDoor%s"), Groups.Num(), WaitingCount, *CoverDetail));
	}
	else if (WaitingCount > 0)
	{
		Report(FString::Printf(TEXT("等待前哨站门开启 %d 队 · %d 队拒绝：%s"), WaitingCount, FailedCount, *FailureReason), false, true,
			FString::Printf(TEXT("result=waiting groups=%d accepted=0 waiting=%d failed=%d reason=%s%s"), Groups.Num(), WaitingCount, FailedCount, *FailureReason, *CoverDetail));
	}
	else
	{
		Report(FString::Printf(TEXT("无法找掩体 · %s"), *FailureReason), false, false,
			FString::Printf(TEXT("result=rejected groups=%d accepted=0 waiting=0 failed=%d reason=%s"), Groups.Num(), FailedCount, *FailureReason));
	}
}

void ARTSPlayerController::OrderSelectedRetreat()
{
	UWorld* World = GetWorld();
	if (!World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	const auto Report = [this](const FString& Notice, bool bValid, bool bPartial, const FString& Log)
	{
		SetOrderNotice(Notice, bValid, bPartial);
		UE_LOG(LogRTSInput, Display, TEXT("RTSRetreatCommand %s"), *Log);
#if !UE_BUILD_SHIPPING
		UKismetSystemLibrary::PrintString(this, FString::Printf(TEXT("[RTSRetreatCommand] %s"), *Log), false, true);
#endif
	};
	URTSCombatSimulation* Simulation = World->GetSubsystem<URTSCombatSimulation>();
	if (!Simulation || !Simulation->IsScenarioStarted())
	{
		Report(TEXT("战斗未开始 · 无法撤退"), false, false, TEXT("result=rejected reason=NotStarted"));
		return;
	}
	const FRTSCombatSnapshot Before = Simulation->GetSnapshot();
	if (IsPaused() || World->IsPaused() || Before.bPaused)
	{
		Report(TEXT("已暂停 · 无法撤退"), false, false, TEXT("result=rejected reason=Paused"));
		return;
	}
	if (Before.Outcome != ERTSCombatOutcome::Ongoing)
	{
		Report(TEXT("战斗已结束 · 无法撤退"), false, false, TEXT("result=rejected reason=Terminal"));
		return;
	}

	TArray<FName> SelectedGroups;
	CollectSelectedCombatGroups(SelectedGroups);
	TArray<FName> Groups;
	for (FName Group : SelectedGroups)
	{
		for (const FRTSCombatSquadSnapshot& Squad : Before.Squads)
		{
			if (Squad.GroupKey == Group && Squad.Faction == ERTSCombatFaction::Friendly)
			{
				Groups.Add(Group);
				break;
			}
		}
	}
	if (Groups.IsEmpty())
	{
		Report(TEXT("未选中有效友队 · 请先左键选择"), false, false, TEXT("result=rejected reason=NoFriendlySelection"));
		return;
	}

	struct FGroupRetreatBefore
	{
		FName Group;
		int32 Attempts = 0;
		int32 ReservedSlots = 0;
		bool bRetreating = false;
		ERTSCombatRetreatPhase Phase = ERTSCombatRetreatPhase::None;
	};
	TArray<FGroupRetreatBefore> States;
	for (FName Group : Groups)
	{
		FGroupRetreatBefore State;
		State.Group = Group;
		for (const FRTSCombatSquadSnapshot& Squad : Before.Squads)
		{
			if (Squad.GroupKey == Group)
			{
				State.Attempts = Squad.RetreatAttempts;
				State.ReservedSlots = Squad.CoverReservedSlots;
				State.bRetreating = Squad.bRetreating;
				State.Phase = Squad.RetreatPhase;
				break;
			}
		}
		States.Add(State);
	}

	int32 StartedCount = 0;
	int32 AlreadyCount = 0;
	int32 WaitingCount = 0;
	int32 FailedCount = 0;
	FString FailureReason;
	for (FGroupRetreatBefore& State : States)
	{
		Simulation->ManualRetreat(State.Group);
	}
	const FRTSCombatSnapshot After = Simulation->GetSnapshot();
	FString Detail;
	for (const FGroupRetreatBefore& State : States)
	{
		const FRTSCombatSquadSnapshot* SquadAfter = nullptr;
		for (const FRTSCombatSquadSnapshot& Squad : After.Squads)
		{
			if (Squad.GroupKey == State.Group)
			{
				SquadAfter = &Squad;
				break;
			}
		}
		const bool bRetreatingAfter = SquadAfter && SquadAfter->bRetreating;
		const int32 AttemptsAfter = SquadAfter ? SquadAfter->RetreatAttempts : State.Attempts;
		const int32 ReservedAfter = SquadAfter ? SquadAfter->CoverReservedSlots : State.ReservedSlots;
		const ERTSDoorWaitType DoorWait = Simulation->GetGroupDoorWaitType(State.Group);
		const bool bStarted = bRetreatingAfter && (!State.bRetreating || AttemptsAfter > State.Attempts);
		const TCHAR* Outcome = TEXT("rejected");
		if (DoorWait == ERTSDoorWaitType::Retreat)
		{
			++WaitingCount;
			Outcome = TEXT("waiting");
		}
		else if (bStarted)
		{
			++StartedCount;
			Outcome = TEXT("started");
		}
		else if (State.bRetreating && bRetreatingAfter)
		{
			++AlreadyCount;
			Outcome = TEXT("already");
		}
		else
		{
			++FailedCount;
			Outcome = TEXT("rejected");
			if (FailureReason.IsEmpty())
			{
				FailureReason = TEXT("无法到达集结点或撤退被移动系统拒绝");
			}
		}
		Detail += FString::Printf(TEXT(" %s=%s attempts=%d->%d reserved=%d->%d phase=%d"), *State.Group.ToString(), Outcome, State.Attempts, AttemptsAfter, State.ReservedSlots, ReservedAfter, SquadAfter ? int32(SquadAfter->RetreatPhase) : 0);
	}

	if (StartedCount > 0)
	{
		FString Notice;
		if (FailedCount == 0 && AlreadyCount == 0 && WaitingCount == 0)
		{
			Notice = FString::Printf(TEXT("已撤退 · %d 队（清空队列并锁定）"), StartedCount);
		}
		else if (FailedCount == 0 && AlreadyCount == 0)
		{
			Notice = FString::Printf(TEXT("已撤退 %d 队 · %d 队等待前哨站门开启（开门后自动撤退）"), StartedCount, WaitingCount);
		}
		else if (FailedCount == 0)
		{
			Notice = FString::Printf(TEXT("已撤退 %d 队 · %d 队已在撤退"), StartedCount, AlreadyCount);
			if (WaitingCount > 0)
			{
				Notice += FString::Printf(TEXT(" · %d 队等待前哨站门开启"), WaitingCount);
			}
		}
		else
		{
			Notice = FString::Printf(TEXT("已撤退 %d 队 · %d 队拒绝：%s"), StartedCount, FailedCount, *FailureReason);
			if (WaitingCount > 0)
			{
				Notice += FString::Printf(TEXT(" · %d 队等待前哨站门开启"), WaitingCount);
			}
		}
		Report(Notice, FailedCount == 0, FailedCount > 0 || WaitingCount > 0,
			FString::Printf(TEXT("result=issued groups=%d started=%d already=%d waiting=%d rejected=%d reason=%s%s"), Groups.Num(), StartedCount, AlreadyCount, WaitingCount, FailedCount, *FailureReason, *Detail));
	}
	else if (WaitingCount > 0 && FailedCount == 0)
	{
		FString Notice = FString::Printf(TEXT("等待前哨站门开启 · %d 队（开门后自动撤退）"), WaitingCount);
		if (AlreadyCount > 0)
		{
			Notice += FString::Printf(TEXT(" · %d 队已在撤退"), AlreadyCount);
		}
		Report(Notice, true, false,
			FString::Printf(TEXT("result=waiting groups=%d started=0 already=%d waiting=%d rejected=0 reason=WaitingDoor%s"), Groups.Num(), AlreadyCount, WaitingCount, *Detail));
	}
	else if (AlreadyCount > 0 && FailedCount == 0)
	{
		Report(FString::Printf(TEXT("%d 队已在撤退中（锁定）"), AlreadyCount), true, false,
			FString::Printf(TEXT("result=already groups=%d started=0 already=%d waiting=0%s"), Groups.Num(), AlreadyCount, *Detail));
	}
	else if (WaitingCount > 0)
	{
		FString Notice = FString::Printf(TEXT("等待前哨站门开启 %d 队 · %d 队拒绝：%s"), WaitingCount, FailedCount, *FailureReason);
		if (AlreadyCount > 0)
		{
			Notice += FString::Printf(TEXT(" · %d 队已在撤退"), AlreadyCount);
		}
		Report(Notice, false, true,
			FString::Printf(TEXT("result=waiting groups=%d started=0 already=%d waiting=%d rejected=%d reason=%s%s"), Groups.Num(), AlreadyCount, WaitingCount, FailedCount, *FailureReason, *Detail));
	}
	else
	{
		Report(FString::Printf(TEXT("撤退被拒绝 · %s"), *FailureReason), false, false,
			FString::Printf(TEXT("result=rejected groups=%d started=0 already=%d waiting=0 rejected=%d reason=%s%s"), Groups.Num(), AlreadyCount, FailedCount, *FailureReason, *Detail));
	}
}

void ARTSPlayerController::OnHotkeyPressed(FKey Key)
{
	const FKey Digits[9] = {EKeys::One, EKeys::Two, EKeys::Three, EKeys::Four, EKeys::Five, EKeys::Six, EKeys::Seven, EKeys::Eight, EKeys::Nine};
	int32 Slot = INDEX_NONE;
	for (int32 Index = 0; Index < 9; ++Index)
	{
		if (Key == Digits[Index])
		{
			Slot = Index;
			break;
		}
	}
	UWorld* World = GetWorld();
	if (Slot == INDEX_NONE || !World || !IsLocalController())
	{
		return;
	}
	if (IsCampaignInputBlocked())
	{
		return;
	}
	const bool bBind = IsInputKeyDown(EKeys::LeftControl) || IsInputKeyDown(EKeys::RightControl);
	if (IsPaused() || World->IsPaused())
	{
		SetOrderNotice(FString::Printf(TEXT("已暂停 · 无法%s编组 %d"), bBind ? TEXT("绑定") : TEXT("召回"), Slot + 1), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSHotkey rejected Slot=%d Bind=%d Reason=Paused"), Slot + 1, bBind ? 1 : 0);
		return;
	}

	if (bBind)
	{
		TArray<TWeakObjectPtr<AActor>> Bound;
		TSet<FName> Members;
		for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
		{
			AActor* Actor = Weak.Get();
			const IRTSSelectable* Candidate = Eligible(Actor);
			if (!Candidate) { continue; }
			const FName MemberKey = Candidate->GetSelectionMemberKey();
			if (MemberKey.IsNone() || Members.Contains(MemberKey)) { continue; }
			Members.Add(MemberKey);
			Bound.Add(Actor);
		}
		if (Bound.IsEmpty())
		{
			SetOrderNotice(FString::Printf(TEXT("未选中队伍 · 无法绑定 Ctrl+%d"), Slot + 1), false);
			UE_LOG(LogRTSInput, Display, TEXT("RTSHotkey rejected Slot=%d Bind=1 Reason=NoSelection"), Slot + 1);
			return;
		}
		HotkeyGroups[Slot] = MoveTemp(Bound);
		SetOrderNotice(FString::Printf(TEXT("已编组 Ctrl+%d · %d 人"), Slot + 1, HotkeyGroups[Slot].Num()), true);
		UE_LOG(LogRTSInput, Display, TEXT("RTSHotkey bound Slot=%d Members=%d"), Slot + 1, HotkeyGroups[Slot].Num());
		return;
	}

	TArray<TWeakObjectPtr<AActor>>& Group = HotkeyGroups[Slot];
	if (Group.IsEmpty())
	{
		SetOrderNotice(FString::Printf(TEXT("编组 %d 为空 · 选中队伍后按 Ctrl+%d 绑定"), Slot + 1, Slot + 1), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSHotkey rejected Slot=%d Bind=0 Reason=Empty"), Slot + 1);
		return;
	}
	TArray<AActor*> Valid;
	TArray<TWeakObjectPtr<AActor>> Kept;
	TSet<FName> Members;
	int32 Removed = 0;
	for (const TWeakObjectPtr<AActor>& Weak : Group)
	{
		AActor* Actor = Weak.Get();
		const IRTSSelectable* Candidate = Eligible(Actor);
		if (!Candidate)
		{
			++Removed;
			continue;
		}
		const FName MemberKey = Candidate->GetSelectionMemberKey();
		if (MemberKey.IsNone() || Members.Contains(MemberKey))
		{
			++Removed;
			continue;
		}
		Members.Add(MemberKey);
		Valid.Add(Actor);
		Kept.Add(Actor);
	}
	Group = MoveTemp(Kept);
	if (Valid.IsEmpty())
	{
		SetOrderNotice(FString::Printf(TEXT("编组 %d 已无可用单位"), Slot + 1), false);
		UE_LOG(LogRTSInput, Display, TEXT("RTSHotkey rejected Slot=%d Bind=0 Reason=AllInvalid Removed=%d"), Slot + 1, Removed);
		return;
	}
	ApplySelectionActors(Valid);
	if (Removed > 0)
	{
		SetOrderNotice(FString::Printf(TEXT("已召回编组 %d · %d 人（已排除 %d 个失效项）"), Slot + 1, Valid.Num(), Removed), true);
	}
	else
	{
		SetOrderNotice(FString::Printf(TEXT("已召回编组 %d · %d 人"), Slot + 1, Valid.Num()), true);
	}
	UE_LOG(LogRTSInput, Display, TEXT("RTSHotkey recalled Slot=%d Selected=%d Removed=%d"), Slot + 1, SelectedActors.Num(), Removed);
}

void ARTSPlayerController::DrawTacticalHUD(AHUD& HUD) const
{
	int32 Width = 0, Height = 0;
	GetViewportSize(Width, Height);
	int32 BoundSlots = 0;
	for (const TArray<TWeakObjectPtr<AActor>>& Group : HotkeyGroups)
	{
		for (const TWeakObjectPtr<AActor>& Weak : Group)
		{
			if (Eligible(Weak.Get()))
			{
				++BoundSlots;
				break;
			}
		}
	}
	RTSSelectionHUD::DrawTacticalBar(HUD, FormationName(), BoundSlots, Width, Height);
}

void ARTSPlayerController::RTSSelectionStatus()
{
#if !UE_BUILD_SHIPPING
	TSet<FName> Groups;
	TArray<FString> Members;
	for (const TWeakObjectPtr<AActor>& Weak : SelectedActors)
	{
		if (const IRTSSelectable* Candidate = Eligible(Weak.Get()))
		{
			Groups.Add(Candidate->GetSelectionGroupKey());
			Members.Add(Candidate->GetSelectionMemberKey().ToString());
		}
	}
	Members.Sort();
	UKismetSystemLibrary::PrintString(this, FString::Printf(TEXT("RTSSelectionStatus groups=%d members=%d stored=%d selecting=%d marquee=%d start=%s end=%s keys=[%s]"),
		Groups.Num(), Members.Num(), SelectedActors.Num(), bSelecting, bMarquee, *SelectionStart.ToString(), *SelectionEnd.ToString(), *FString::Join(Members, TEXT(","))), false, true);
#endif
}

void ARTSPlayerController::RTSSelectionCursor(int32 X, int32 Y)
{
#if !UE_BUILD_SHIPPING
	SetMouseLocation(X, Y);
#endif
}

void ARTSPlayerController::RTSCameraStatus()
{
	UE_LOG(LogRTSInput, Display, TEXT("RTSCameraStatus Controller=%s Paused=%d Cursor=%d Held=%u Drag=%d Edge=%d"),
		*GetName(), IsPaused(), bShowMouseCursor, static_cast<uint32>(HeldMoveKeys), bDragging, bEnableEdgePan);
	if (const ARTSCameraPawn* CameraPawn = Cast<ARTSCameraPawn>(GetPawn()); IsValid(CameraPawn))
	{
		CameraPawn->LogCameraState(TEXT("Status"));
	}
}

void ARTSPlayerController::RTSQueueStatus()
{
	UWorld* World = GetWorld();
	if (!World)
	{
		return;
	}
	TArray<FName> Groups;
	CollectSelectedCombatGroups(Groups);
	LogP2(FString::Printf(TEXT("QueueStatus pendingAttackMove=%d selectedGroups=%d selectedActors=%d"), bAttackMovePending ? 1 : 0, Groups.Num(), SelectedActors.Num()));
	const URTSSquadMovementSubsystem* System = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!System)
	{
		return;
	}
	for (FName Group : Groups)
	{
		const FRTSSquadQueueSnapshot Snapshot = System->GetQueueSnapshot(Group);
		FString Orders;
		for (int32 Index = 0; Index < Snapshot.Ordered.Num(); ++Index)
		{
			const FRTSSquadOrder& Order = Snapshot.Ordered[Index];
			Orders += FString::Printf(TEXT(" #%d:type=%d,target=%s,dest=(%.0f,%.0f),queue=%d"),
				Index + 1, int32(Order.Type), *Order.TargetUnitKey.ToString(), Order.Destination.X, Order.Destination.Y, Order.bQueue ? 1 : 0);
		}
		LogP2(FString::Printf(TEXT("QueueStatus group=%s valid=%d active=%d tempPause=%d holding=%d pending=%d ordered=%d%s"),
			*Group.ToString(), Snapshot.bValid ? 1 : 0, Snapshot.bHasActive ? 1 : 0, Snapshot.bTemporaryPause ? 1 : 0,
			Snapshot.bHolding ? 1 : 0, Snapshot.Pending.Num(), Snapshot.Ordered.Num(), *Orders));
	}
}
