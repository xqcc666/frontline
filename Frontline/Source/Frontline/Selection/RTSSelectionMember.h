#pragma once

#include "GameFramework/Actor.h"
#include "RTSSelectable.h"
#include "RTSSelectionMember.generated.h"

class UStaticMeshComponent;
class UMaterialInstanceDynamic;

/** Combat side used by the original fictional energy-pulse scenario. */
UENUM(BlueprintType)
enum class ERTSCombatFaction : uint8
{
	Friendly,
	Enemy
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
	bool InitializeCombatMember(FName InMemberKey, FName InGroupKey, FLinearColor TeamColor, ERTSCombatFaction InFaction);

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
	virtual void Tick(float DeltaSeconds) override;

private:
	UPROPERTY(Transient)
	TArray<TObjectPtr<UStaticMeshComponent>> TeamParts;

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
};
