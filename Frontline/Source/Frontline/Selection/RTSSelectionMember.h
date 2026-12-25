#pragma once

#include "GameFramework/Actor.h"
#include "RTSSelectable.h"
#include "RTSSelectionMember.generated.h"

class UStaticMeshComponent;
class UMaterialInstanceDynamic;
class USceneComponent;

/** Combat side used by the original fictional energy-pulse scenario. */
UENUM(BlueprintType)
enum class ERTSCombatFaction : uint8
{
	Friendly,
	Enemy
};

/** Plain C++ combat role for P8 units (not reflected; read by later combat/movement steps). */
enum class ERTSCombatMemberRole : uint8
{
	Infantry,
	AntiArmorInfantry,
	ArmoredVehicle
};

/** Runtime-only stand-in; not a soldier, controller or squad. */
UCLASS(NotPlaceable)
class FRONTLINE_API ARTSSelectionMember : public AActor, public IRTSSelectable
{
	GENERATED_BODY()

public:
	ARTSSelectionMember();

	// Initialize once on a deferred spawn, before FinishSpawning.
	bool InitializeSelectionMember(FName InMemberKey, FName InGroupKey, FLinearColor TeamColor);
	// Combat-enabled variant: enemy members are excluded from selection and squad movement.
	bool InitializeCombatMember(FName InMemberKey, FName InGroupKey, FLinearColor TeamColor, ERTSCombatFaction InFaction, ERTSCombatMemberRole InRole = ERTSCombatMemberRole::Infantry);

	// P8 plain C++ role state.
	ERTSCombatMemberRole GetCombatRole() const { return CombatRole; }
	bool IsArmoredVehicle() const { return CombatRole == ERTSCombatMemberRole::ArmoredVehicle; }
	bool IsAntiArmorInfantry() const { return CombatRole == ERTSCombatMemberRole::AntiArmorInfantry; }

	// P8 vehicle hull / independent turret interface (plain C++, usable by combat and movement steps).
	// Hull yaw/forward always follows the actor transform (vehicle head follows movement).
	float GetHullYawWorld() const;
	FVector GetHullForwardWorld() const;
	float GetTurretYawWorld() const;
	float GetTurretRelativeYaw() const;
	float GetBarrelPitch() const;
	FVector GetMuzzleWorldLocation() const;
	// Aim the turret independently of the hull. Non-immediate calls rotate in Tick at turret/barrel rates.
	void SetTurretAimToWorldLocation(const FVector& WorldLocation, bool bImmediate = false);
	void SetTurretAimYawWorld(float WorldYawDeg, bool bImmediate = false);
	void ClearTurretAim(bool bImmediate = false);
	bool IsTurretAiming() const { return bTurretHasAim; }

	virtual FName GetSelectionMemberKey() const override { return MemberKey; }
	virtual FName GetSelectionGroupKey() const override { return GroupKey; }
	virtual FVector GetSelectionAnchor() const override;
	virtual bool IsSelectionEligible() const override;
	virtual AActor* GetSelectionActor() override { return this; }

	bool IsCombatMember() const { return bCombatMember; }
	ERTSCombatFaction GetCombatFaction() const { return CombatFaction; }
	bool IsCombatAlive() const { return bCombatAlive; }
	// P5 fog presentation: hide/show only visual parts, shadows and the ECC_Visibility click response.
	// Never hides the actor itself; restores only what this call changed.
	void SetCombatFogHidden(bool bHide);
	bool IsCombatFogHidden() const;
	int32 GetVisualPartCount() const;
	int32 GetVisibleVisualPartCount() const;
	int32 GetShadowCastingPartCount() const;
	bool IsClickVisibilityBlocked() const;
	void SetCombatAlive(bool bAlive);
	void NotifyCombatShot();
	void NotifyCombatHit();
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

private:
	void ApplyVehicleTurretTransform();
	void TickVehicleTurret(float DeltaSeconds);
	bool BuildVehicleVisual();

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> TeamParts;

	// Visual part groups: humanoid body (default), hidden P8 shoulder launcher, and the shared P8 vehicle model.
	TArray<TObjectPtr<UStaticMeshComponent>> HumanoidParts;
	TArray<TObjectPtr<UStaticMeshComponent>> AntiArmorParts;
	TArray<TObjectPtr<UStaticMeshComponent>> ActiveVisualParts;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> VehicleVisualParts;

	UPROPERTY(Transient)
	TArray<TObjectPtr<UMaterialInstanceDynamic>> VehicleMaterials;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> VehicleTurretRoot;

	UPROPERTY(Transient)
	TObjectPtr<USceneComponent> VehicleBarrelPivot;

	UPROPERTY(Transient)
	FName MemberKey;

	UPROPERTY(Transient)
	FName GroupKey;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> TeamMaterial;

	FLinearColor BaseTeamColor = FLinearColor::White;
	ERTSCombatFaction CombatFaction = ERTSCombatFaction::Friendly;
	bool bCombatMember = false;
	bool bCombatAlive = true;
	float ShotFlash = 0.0f;
	float HitFlash = 0.0f;
	bool bFlashApplied = false;

	ERTSCombatMemberRole CombatRole = ERTSCombatMemberRole::Infantry;
	bool bVehicleVisualBuilt = false;
	bool bTurretHasAim = false;
	float TurretYawWorldDeg = 0.0f;
	float TurretAimYawWorldDeg = 0.0f;
	float BarrelPitchDeg = 0.0f;
	float BarrelAimPitchDeg = 0.0f;
	static constexpr float TurretTurnRateDeg = 120.0f;
	static constexpr float BarrelPitchRateDeg = 45.0f;
	static constexpr float MinBarrelPitchDeg = -14.0f;
	static constexpr float MaxBarrelPitchDeg = 8.0f;
};
