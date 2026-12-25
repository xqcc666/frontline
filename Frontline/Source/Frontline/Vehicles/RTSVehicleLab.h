// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "GameFramework/GameModeBase.h"
#include "GameFramework/HUD.h"
#include "GameFramework/PlayerController.h"
#include "RTSVehicleLab.generated.h"

class UStaticMesh;
class UStaticMeshComponent;
class UMaterialInterface;
class UMaterialInstanceDynamic;
class USceneComponent;
class ACameraActor;
class ARTSVehicleLabGameMode;

// Shared armor rule result (defined here so combat units reuse the original P8 rule without copying it).
// Zone labels: 正面 / 侧面 / 后部 / 顶部. Used by lab live shots, self check and Test_Combat P8 combat.
struct FP8ArmorOutcome
{
	FString ZoneLabel;
	float ObliquityDeg = 0.0f;
	float EffectiveArmor = 0.0f;
	bool bPenetrated = false;
	float Damage = 0.0f;
	FString ResultLabel;
};

// Reusable P8 armored-car visual recipe: the same hull, tracks, wheels, turret and barrel geometry
// built by the standalone vehicle lab, shared with combat units (no movement logic included).
struct FRTSVehicleVisualStyle
{
	FLinearColor Hull = FLinearColor(0.07f, 0.24f, 0.11f);
	FLinearColor HullUpper = FLinearColor(0.12f, 0.38f, 0.18f);
	FLinearColor Track = FLinearColor(0.025f, 0.028f, 0.032f);
	FLinearColor Wheel = FLinearColor(0.86f, 0.79f, 0.56f);
	FLinearColor Turret = FLinearColor(1.0f, 0.36f, 0.04f);
	FLinearColor Mantlet = FLinearColor(0.82f, 0.25f, 0.03f);
	FLinearColor Barrel = FLinearColor(1.0f, 0.82f, 0.18f);
	FLinearColor Dark = FLinearColor(0.075f, 0.08f, 0.09f);
	FLinearColor MoveMarker = FLinearColor(0.10f, 1.0f, 0.40f);
	FLinearColor AimMarker = FLinearColor(1.0f, 0.08f, 0.08f);
};

struct FRTSVehicleVisualParts
{
	TArray<UStaticMeshComponent*> Parts;
	TArray<UMaterialInstanceDynamic*> Materials;
	USceneComponent* TurretRoot = nullptr;
	USceneComponent* BarrelPivot = nullptr;
	USceneComponent* MoveMarkerRoot = nullptr;
	USceneComponent* AimMarkerRoot = nullptr;
	int32 PartCount = 0;
	bool bSuccess = false;
};

struct FRTSVehicleVisualBuilder
{
	static FRTSVehicleVisualStyle MakeLabStyle();
	static FRTSVehicleVisualStyle MakeFriendlyCombatStyle();
	static FRTSVehicleVisualStyle MakeEnemyCombatStyle();
	// Builds the vehicle parts onto Owner/SceneRoot. bCreateMarkers only for the lab (move/aim markers; combat has none).
	static bool Build(AActor* Owner, USceneComponent* SceneRoot, const FRTSVehicleVisualStyle& Style, bool bCreateMarkers, FRTSVehicleVisualParts& OutParts);
};

// P8 standalone vehicle test lab: armored car built from engine BasicShapes with dynamic Color materials.
// Right click drives the selected side, left click independently rotates the vehicle turret, X cancels, R resets both sides.
UCLASS()
class FRONTLINE_API ARTSVehicleLabVehicle : public AActor
{
	GENERATED_BODY()

public:
	ARTSVehicleLabVehicle();
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

	// Visible open arena half extent in cm (the Test_Vehicles plane is verified clear within +-2600 cm).
	static constexpr float BoundsHalfExtent = 2400.0f;
	// Real hull outer edge around the actor origin (cm): fenders/tracks length 392, wheel outer width 294.
	static constexpr float HullHalfLength = 196.0f;
	static constexpr float HullHalfWidth = 147.0f;

	void IssueMoveTarget(const FVector2D& Target, bool bFromUser);
	void IssueAimPoint(const FVector2D& Target, bool bFromUser);
	void StopVehicle();
	void ResetPose();

	// Firing order: the turret turns to the target and only fires once aligned (checked by the game mode).
	void IssueFireOrder(const FVector2D& Target);
	void UpdateFireOrderTarget(const FVector2D& Target);
	void ClearFireOrder();
	bool HasFireOrder() const { return bHasFireOrder; }
	bool IsFireOrderAligned() const { return bHasFireOrder && bAimAligned; }

	void SetDisabled(bool bInDisabled);
	bool IsDisabled() const { return bDisabled; }
	bool IsBlockedBySquad() const { return bBlockedBySquad; }
	FVector GetMuzzleWorldLocation() const;

	bool HasUserCommand() const { return bUserCommanded; }
	FVector2D GetBodyLocation2D() const;
	float GetBodyYaw() const { return BodyYawDeg; }
	float GetTurretYaw() const { return TurretYawDeg; }
	float GetTurretRelativeYaw() const { return FMath::FindDeltaAngleDegrees(BodyYawDeg, TurretYawDeg); }
	float GetBarrelPitch() const { return BarrelPitchDeg; }
	float GetSpeed() const { return CurrentSpeed; }
	bool HasMoveTarget() const { return bHasMoveTarget; }
	bool HasAimPoint() const { return bHasAimPoint; }
	bool HasArrived() const { return bArrived; }
	bool IsAimAligned() const { return bAimAligned; }
	FVector2D GetMoveTarget() const { return MoveTarget2D; }
	FVector2D GetAimPoint() const { return AimPoint2D; }
	FVector2D GetFireOrderTarget() const { return FireTarget2D; }
	const TCHAR* GetMoveStateLabel() const;
	const TCHAR* GetTurretStateLabel() const;
	FString GetLastEventText() const { return LastEventText; }
	double GetLastEventTime() const { return LastEventTime; }

private:
	void BuildVehicle();
	UMaterialInstanceDynamic* MakeMaterial(const FLinearColor& Color);
	UStaticMeshComponent* AddPart(USceneComponent* Parent, UStaticMesh* Mesh, UMaterialInstanceDynamic* Material,
		const FVector& Location, const FRotator& Rotation, const FVector& Scale, const TCHAR* NamePrefix, bool bCastShadow = true);
	void TickBody(float DeltaSeconds);
	void TickTurret(float DeltaSeconds);
	void UpdateMarkers();
	void LogEvent(const FString& Line, const FLinearColor& Color);
	void LogMoveArrived(const FVector2D& Pos);

	UPROPERTY(VisibleAnywhere, Category="P8Lab")
	TObjectPtr<USceneComponent> SceneRoot;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> TurretRoot;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> BarrelPivot;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> MoveMarkerRoot;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> AimMarkerRoot;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> BaseShapeMaterial;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialInstanceDynamic>> DynamicMaterials;

	// Tuning (cm / s / degrees).
	static constexpr float MaxSpeed = 650.0f;
	static constexpr float Acceleration = 520.0f;
	static constexpr float Deceleration = 900.0f;
	static constexpr float BodyTurnRateDeg = 90.0f;
	static constexpr float TurretTurnRateDeg = 120.0f;
	static constexpr float BarrelPitchRateDeg = 45.0f;
	static constexpr float ArrivalRadius = 48.0f;
	static constexpr float MinBarrelPitchDeg = -14.0f;
	static constexpr float MaxBarrelPitchDeg = 8.0f;

	FVector2D MoveTarget2D = FVector2D::ZeroVector;
	FVector2D AimPoint2D = FVector2D::ZeroVector;
	FVector2D FireTarget2D = FVector2D::ZeroVector;
	float BodyYawDeg = 0.0f;
	float TurretYawDeg = 0.0f;
	float BarrelPitchDeg = 0.0f;
	float CurrentSpeed = 0.0f;
	bool bHasMoveTarget = false;
	bool bArrived = false;
	bool bHasAimPoint = false;
	bool bHasFireOrder = false;
	bool bAimAligned = false;
	bool bAimLockLogged = false;
	bool bUserCommanded = false;
	bool bDisabled = false;
	bool bBlockedBySquad = false;
	bool bBuilt = false;
	double MoveStartTime = 0.0;
	FString LastEventText;
	double LastEventTime = 0.0;
};

// Compact Chinese Canvas panel: selection, HP, cooldown, controls, last hit direction/result/damage.
UCLASS()
class FRONTLINE_API ARTSVehicleLabHUD : public AHUD
{
	GENERATED_BODY()

public:
	virtual void DrawHUD() override;

private:
	TWeakObjectPtr<ARTSVehicleLabVehicle> Vehicle;
};

// Mouse/keyboard controller: Tab select side, Space fire selected side, right click move selected side,
// left click independent turret aim, 1/2/3 squad test positions, X cancel/stop, R reset both sides.
UCLASS()
class FRONTLINE_API ARTSVehicleLabController : public APlayerController
{
	GENERATED_BODY()

public:
	ARTSVehicleLabController();

protected:
	virtual void BeginPlay() override;
	virtual void SetupInputComponent() override;

private:
	void OnRightClick();
	void OnLeftClick();
	void OnStopPressed();
	void OnResetPressed();
	void OnTabPressed();
	void OnFirePressed();
	void OnTestPos1Pressed();
	void OnTestPos2Pressed();
	void OnTestPos3Pressed();
	bool CursorToGround(FVector2D& OutPoint, bool& bOutClamped) const;
	ARTSVehicleLabVehicle* FindVehicle() const;
	ARTSVehicleLabGameMode* FindLabGameMode() const;
};

// Compact P8 yield measurements for one vehicle move or one squad move order.
struct FP8YieldStats
{
	bool bActive = false;
	bool bHasMeasure = false;
	int32 YieldedMask = 0;
	float MinClearance = 100000.0f;
	int32 PenetrationCount = 0;
	float MinSpacing = 100000.0f;
	double StartTime = 0.0;
	FVector2D StartPos = FVector2D::ZeroVector;

	void Reset() { *this = FP8YieldStats(); }
};

// Standalone test game mode: fixed oblique camera, arena boundary frame, vehicle + 3-person squad,
// shared armor rules, read-only startup rule self check.
UCLASS()
class FRONTLINE_API ARTSVehicleLabGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ARTSVehicleLabGameMode();
	virtual void StartPlay() override;
	virtual void Tick(float DeltaSeconds) override;

	static const FVector CameraLocation;
	static const FRotator CameraRotation;
	static constexpr float CameraFieldOfView = 70.0f;

	static constexpr float VehicleMaxHP = 100.0f;
	static constexpr float SquadMaxHP = 100.0f;
	static constexpr float VehicleReloadSeconds = 2.5f;
	static constexpr float SquadReloadSeconds = 3.0f;
	static constexpr float PenetrationPower = 90.0f;
	static constexpr float SquadSpeed = 250.0f;
	static constexpr float SquadArriveRadius = 18.0f;
	static constexpr float SquadSlotSpacing = 110.0f;
	// Infantry body radius combined with the hull outer edge for the hard obstacle.
	static constexpr float InfantryRadius = 36.0f;
	static constexpr float YieldSpeed = 280.0f;
	static constexpr float SquadMinSeparation = 62.0f;

	// Input actions routed from the controller.
	void ToggleSelection();
	void RequestFireSelected();
	void CancelSelected();
	void ResetBothSides();
	void OrderSquadMoveTo(const FVector2D& Point, bool bFromUser);
	void OrderSquadToTestPosition(int32 SlotIndex);

	// Shared real rule, used by live fire and the read-only self check.
	static FP8ArmorOutcome EvaluateArmor(const FVector2D& TargetPos, float TargetYawDeg, const FVector2D& ShooterPos, bool bArmoredTarget);
	static FP8ArmorOutcome EvaluateTopRule(bool bArmoredTarget);
	static FP8ArmorOutcome ResolveArmorRule(const FString& ZoneLabel, float ObliquityDeg, bool bArmoredTarget);

	// Queries for HUD / input.
	ARTSVehicleLabVehicle* GetVehicle() const { return Vehicle; }
	bool IsSquadSelected() const { return bSquadSelected; }
	float GetVehicleHP() const { return VehicleHP; }
	float GetSquadHP() const { return SquadHP; }
	float GetVehicleCooldown() const { return VehicleCooldown; }
	float GetSquadCooldown() const { return SquadCooldown; }
	bool IsVehicleDestroyed() const { return bVehicleDestroyed; }
	bool IsSquadDestroyed() const { return bSquadDestroyed; }
	bool IsSquadMoving() const { return bSquadMoving; }
	bool IsSquadArrived() const { return bSquadArrived; }
	const TCHAR* GetSelectedSideLabel() const;
	const TCHAR* GetSquadStateLabel() const;
	const FString& GetSquadMoveLabel() const { return SquadMoveLabel; }
	FVector2D GetSquadCenter2D() const;
	FVector2D GetSquadMemberPos(int32 Index) const;
	FVector2D GetSquadMoveTarget() const { return SquadMoveCenter; }
	float GetSquadYaw() const { return SquadYawDeg; }
	const FString& GetLastCombatText() const { return LastCombatText; }
	FLinearColor GetLastCombatColor() const { return LastCombatColor; }
	double GetLastCombatTime() const { return LastCombatTime; }
	const FString& GetNoteText() const { return NoteText; }
	double GetNoteTime() const { return NoteTime; }
	// P8 unilateral yield: called by the vehicle for every body substep after its new pose is committed.
	void OnVehicleBodyStep(const FVector2D& PrevPos, float PrevYawDeg, const FVector2D& NewPos, float NewYawDeg, float StepDt);
	void EndVehicleYieldSession(bool bReached, const FVector2D& Pos);
	void ResetVehicleYieldSession();

private:
	void SpawnArena();
	void SpawnVehicleAndCamera();
	void BuildSquad();
	void BuildTracersAndFX();
	void ResetSquadState();
	void ApplySquadTint(bool bDestroyed);
	void UpdateSquadVisuals();
	void RunStartupSelfCheck();
	void LogP8(const FString& Line, const FLinearColor& Color = FLinearColor(1.0f, 0.85f, 0.35f));
	void SetNote(const FString& Text);
	void FireVehicleAtSquad();
	void FireSquadAtVehicle();
	void MarkVehicleDestroyed();
	void MarkSquadDestroyed();
	void TickSquadMovement(float DeltaSeconds);
	void ShowTracer(UStaticMeshComponent* Tracer, const FVector& Start, const FVector& End, float Duration, bool bFromVehicle);
	int32 FindSquadMemberNearest(const FVector2D& Point) const;
	FVector2D ResolvePointOutsideHullRadius(const FVector2D& Point, const FVector2D& HullPos, float HullYawDeg, float Radius) const;
	FVector2D ResolvePointOutsideHull(const FVector2D& Point, const FVector2D& HullPos, float HullYawDeg) const;
	float SignedClearanceToHull(const FVector2D& Point, const FVector2D& HullPos, float HullYawDeg) const;
	void SanitizeSquadGoals(FVector2D Goals[3], const FVector2D& HullPos, float HullYawDeg) const;
	void ConstrainSquadAgainstHull(const FVector2D& HullPos, float HullYawDeg, float WorldLimit);
	void RecordSquadMetrics(const FVector2D& HullPos, float HullYawDeg, FP8YieldStats* Stats) const;
	void EndSquadMoveYieldSession(const FVector2D& Center, bool bArrived);
	FVector2D TestSlotWorld(int32 SlotIndex, int32 MemberIndex) const;
	float TestSlotYaw(int32 SlotIndex) const;
	void StartSquadMove(const FVector2D Goals[3], const FVector2D& Center, float YawDeg, const FString& Label);
	void PlanSquadMemberPath(int32 MemberIndex, const FString& Reason, bool bReplan);

	UPROPERTY(EditDefaultsOnly, Category="P8Lab")
	bool bRunStartupSelfCheck = true;

	UPROPERTY(Transient)
	TObjectPtr<ARTSVehicleLabVehicle> Vehicle;

	UPROPERTY(Transient)
	TObjectPtr<ACameraActor> CameraActor;

	UPROPERTY(Transient)
	TObjectPtr<AActor> ArenaActor;

	UPROPERTY(Transient)
	TObjectPtr<AActor> SquadActor;

	UPROPERTY(Transient)
	TArray<TObjectPtr<USceneComponent>> SquadMemberRoots;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialInstanceDynamic>> SquadMIDs;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> SquadMeshComps;

	UPROPERTY(Transient)
	TObjectPtr<UStaticMeshComponent> VehicleTracer;

	UPROPERTY(Transient)
	TObjectPtr<UStaticMeshComponent> SquadTracer;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInterface> BaseShapeMaterial;

	TArray<FLinearColor> SquadMIDBaseColors;

	FVector2D SquadMemberPos[3];
	FVector2D SquadMemberGoal[3];
	float SquadYawDeg = 180.0f;
	FVector2D SquadMoveCenter = FVector2D::ZeroVector;
	FString SquadMoveLabel;
	int32 SquadYieldSide[3] = { 0, 0, 0 };
	// Shared planner A* actually used for this order (replaces the old hand-written radial detour flag).
	bool bSquadDetourUsed = false;
	// Per-run shared planner + ORCA state, one path/waypoint cursor per soldier.
	TArray<FVector> SquadMemberPath[3];
	int32 SquadMemberWaypoint[3] = { 0, 0, 0 };
	FVector2D SquadMemberVel[3];
	FVector2D SquadMemberLastHullPos[3];
	float SquadMemberLastHullYaw[3] = { 0.0f, 0.0f, 0.0f };
	float SquadMemberReplanCooldown[3] = { 0.0f, 0.0f, 0.0f };
	float SquadMemberValidateTimer[3] = { 0.0f, 0.0f, 0.0f };
	float SquadMemberStallSeconds[3] = { 0.0f, 0.0f, 0.0f };
	bool bSquadMemberNoPath[3] = { false, false, false };
	int32 SquadReplanCount = 0;
	int32 SquadPathFailCount = 0;
	int32 SquadOrcaCalls = 0;
	int32 SquadOrcaChanged = 0;
	int32 SquadOrcaInfeasible = 0;
	int32 SquadOrcaUnchanged = 0;
	float SquadOrcaMaxDelta = 0.0f;
	FP8YieldStats VehicleYieldStats;
	FP8YieldStats SquadMoveYieldStats;
	bool bSquadHasMoveOrder = false;
	bool bSquadMoving = false;
	bool bSquadArrived = true;
	double SquadMoveStartTime = 0.0;
	bool bSquadBuilt = false;

	float VehicleHP = VehicleMaxHP;
	float VehicleCooldown = 0.0f;
	float SquadHP = SquadMaxHP;
	float SquadCooldown = 0.0f;
	bool bVehicleDestroyed = false;
	bool bSquadDestroyed = false;

	bool bSquadSelected = false;

	FString LastCombatText;
	FLinearColor LastCombatColor = FLinearColor(0.9f, 0.92f, 0.96f);
	double LastCombatTime = -100.0;
	FString NoteText;
	double NoteTime = -100.0;

	float VehicleTracerUntil = 0.0f;
	float SquadTracerUntil = 0.0f;

	bool bStartupLogged = false;
};
