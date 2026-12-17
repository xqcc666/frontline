#include "RTSSelectionMember.h"

#include "Components/CapsuleComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "UObject/ConstructorHelpers.h"

namespace
{
	const FName ColorParameter(TEXT("Color"));
	constexpr double AnchorHeight = 180.0;
	const FName FogHiddenVisTag(TEXT("RTSFogHiddenVis"));
	const FName FogHiddenShadowTag(TEXT("RTSFogHiddenShadow"));
	const FName FogClickHiddenTag(TEXT("RTSFogClickHidden"));
	const TCHAR* const FogClickOrigPrefix = TEXT("RTSFogClickOrig");

	UCapsuleComponent* FindClickCapsule(const ARTSSelectionMember& Member)
	{
		return Member.FindComponentByClass<UCapsuleComponent>();
	}
}

ARTSSelectionMember::ARTSSelectionMember()
{
	PrimaryActorTick.bCanEverTick = true;
	SetFlags(RF_Transient);
	SetCanBeDamaged(false);

	USceneComponent* Feet = CreateDefaultSubobject<USceneComponent>(TEXT("Feet"));
	SetRootComponent(Feet);

	UCapsuleComponent* ClickTarget = CreateDefaultSubobject<UCapsuleComponent>(TEXT("VisibilityTarget"));
	ClickTarget->SetupAttachment(Feet);
	ClickTarget->SetRelativeLocation(FVector(0.0, 0.0, AnchorHeight));
	ClickTarget->InitCapsuleSize(132.0f, 180.0f);
	ClickTarget->SetCollisionEnabled(ECollisionEnabled::QueryOnly);
	ClickTarget->SetCollisionResponseToAllChannels(ECR_Ignore);
	ClickTarget->SetCollisionResponseToChannel(ECC_Visibility, ECR_Block);
	ClickTarget->SetGenerateOverlapEvents(false);
	ClickTarget->SetCanEverAffectNavigation(false);

	static ConstructorHelpers::FObjectFinder<UStaticMesh> Cube(TEXT("/Engine/BasicShapes/Cube.Cube"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Sphere(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Cylinder(TEXT("/Engine/BasicShapes/Cylinder.Cylinder"));
	static ConstructorHelpers::FObjectFinder<UMaterialInterface> Tint(TEXT("/Engine/BasicShapes/BasicShapeMaterial.BasicShapeMaterial"));

	const auto Part = [this, Feet](const TCHAR* Name, UStaticMesh* Mesh, FVector Location, FVector Scale, bool bTeam, FRotator Rotation = FRotator::ZeroRotator)
	{
		UStaticMeshComponent* Component = CreateDefaultSubobject<UStaticMeshComponent>(FName(Name));
		Component->SetupAttachment(Feet);
		Component->SetStaticMesh(Mesh);
		Component->SetRelativeLocationAndRotation(Location, Rotation);
		Component->SetRelativeScale3D(Scale);
		Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component->SetGenerateOverlapEvents(false);
		Component->SetCanEverAffectNavigation(false);
		if (bTeam)
		{
			Component->SetMaterial(0, Tint.Object);
			TeamParts.Add(Component);
		}
	};

	// Enlarged tabletop figurine: rounded head, shoulder pads and segmented limbs.
	Part(TEXT("Base"), Cylinder.Object, {0, 0, 9}, {2.60, 2.60, 0.18}, true);
	Part(TEXT("Chest"), Cube.Object, {0, 0, 224}, {1.07, 1.45, 1.03}, true);
	Part(TEXT("Belt"), Cube.Object, {0, 0, 164}, {0.98, 1.23, 0.24}, false);
	Part(TEXT("Head"), Sphere.Object, {8, 0, 313}, {0.94, 0.98, 0.94}, true);
	Part(TEXT("Face"), Cube.Object, {48, 0, 312}, {0.16, 0.67, 0.29}, false);
	Part(TEXT("LeftArm"), Cube.Object, {0, -96, 205}, {0.60, 0.49, 1.30}, true, {0, 0, -10});
	Part(TEXT("RightArm"), Cube.Object, {0, 96, 205}, {0.60, 0.49, 1.30}, true, {0, 0, 10});
	Part(TEXT("LeftLeg"), Cube.Object, {-4, -40, 96}, {0.66, 0.53, 1.27}, true);
	Part(TEXT("RightLeg"), Cube.Object, {-4, 40, 96}, {0.66, 0.53, 1.27}, true);
	Part(TEXT("LeftBoot"), Cube.Object, {12, -40, 30}, {0.98, 0.61, 0.29}, false);
	Part(TEXT("RightBoot"), Cube.Object, {12, 40, 30}, {0.98, 0.61, 0.29}, false);
}

bool ARTSSelectionMember::InitializeSelectionMember(FName InMemberKey, FName InGroupKey, FLinearColor TeamColor)
{
	if (!MemberKey.IsNone() || InMemberKey.IsNone() || InGroupKey.IsNone() || InMemberKey == InGroupKey || HasActorBegunPlay() || TeamParts.IsEmpty())
	{
		return false;
	}
	for (const UStaticMeshComponent* Part : TeamParts)
	{
		if (!Part->GetStaticMesh() || !Part->GetMaterial(0))
		{
			return false;
		}
	}
	UMaterialInstanceDynamic* Material = UMaterialInstanceDynamic::Create(TeamParts[0]->GetMaterial(0), this);
	if (!Material)
	{
		return false;
	}
	Material->SetVectorParameterValue(ColorParameter, TeamColor);
	for (UStaticMeshComponent* Part : TeamParts)
	{
		Part->SetMaterial(0, Material);
	}
	TeamMaterial = Material;
	BaseTeamColor = TeamColor;
	MemberKey = InMemberKey;
	GroupKey = InGroupKey;
	return true;
}

bool ARTSSelectionMember::InitializeCombatMember(FName InMemberKey, FName InGroupKey, FLinearColor TeamColor, ERTSCombatFaction InFaction)
{
	if (bCombatMember)
	{
		return false;
	}
	if (!InitializeSelectionMember(InMemberKey, InGroupKey, TeamColor))
	{
		return false;
	}
	CombatFaction = InFaction;
	bCombatMember = true;
	bCombatAlive = true;
	return true;
}

void ARTSSelectionMember::SetCombatFogHidden(bool bHide)
{
	if (!bCombatMember)
	{
		return;
	}
	TArray<UStaticMeshComponent*> Meshes;
	GetComponents<UStaticMeshComponent>(Meshes);
	UCapsuleComponent* Click = FindClickCapsule(*this);
	if (bHide)
	{
		for (UStaticMeshComponent* Mesh : Meshes)
		{
			if (!Mesh)
			{
				continue;
			}
			// Only change parts that were visible/casting so original rules are kept for the rest.
			if (Mesh->IsVisible() && !Mesh->ComponentTags.Contains(FogHiddenVisTag))
			{
				Mesh->ComponentTags.AddUnique(FogHiddenVisTag);
				Mesh->SetVisibility(false, false);
			}
			if (Mesh->CastShadow && !Mesh->ComponentTags.Contains(FogHiddenShadowTag))
			{
				Mesh->ComponentTags.AddUnique(FogHiddenShadowTag);
				Mesh->SetCastShadow(false);
			}
		}
		if (Click && !Click->ComponentTags.Contains(FogClickHiddenTag))
		{
			const ECollisionResponse Original = Click->GetCollisionResponseToChannel(ECC_Visibility);
			if (Original != ECR_Ignore)
			{
				Click->ComponentTags.AddUnique(FogClickHiddenTag);
				Click->ComponentTags.AddUnique(FName(*FString::Printf(TEXT("%s%d"), FogClickOrigPrefix, int32(Original))));
				Click->SetCollisionResponseToChannel(ECC_Visibility, ECR_Ignore);
			}
		}
	}
	else
	{
		for (UStaticMeshComponent* Mesh : Meshes)
		{
			if (!Mesh)
			{
				continue;
			}
			if (Mesh->ComponentTags.Contains(FogHiddenVisTag))
			{
				Mesh->ComponentTags.Remove(FogHiddenVisTag);
				Mesh->SetVisibility(true, false);
			}
			if (Mesh->ComponentTags.Contains(FogHiddenShadowTag))
			{
				Mesh->ComponentTags.Remove(FogHiddenShadowTag);
				Mesh->SetCastShadow(true);
			}
		}
		if (Click && Click->ComponentTags.Contains(FogClickHiddenTag))
		{
			ECollisionResponse Original = ECR_Block;
			const FString Prefix(FogClickOrigPrefix);
			for (const FName& Tag : Click->ComponentTags)
			{
				const FString TagText = Tag.ToString();
				if (TagText.StartsWith(Prefix))
				{
					Original = static_cast<ECollisionResponse>(FCString::Atoi(*TagText.Mid(Prefix.Len())));
					break;
				}
			}
			Click->SetCollisionResponseToChannel(ECC_Visibility, Original);
			Click->ComponentTags.Remove(FogClickHiddenTag);
			Click->ComponentTags.RemoveAll([Prefix](const FName& Tag)
			{
				return Tag.ToString().StartsWith(Prefix);
			});
		}
	}
}

bool ARTSSelectionMember::IsCombatFogHidden() const
{
	const UCapsuleComponent* Click = FindClickCapsule(*this);
	return Click && Click->ComponentTags.Contains(FogClickHiddenTag);
}

int32 ARTSSelectionMember::GetVisualPartCount() const
{
	TArray<UStaticMeshComponent*> Meshes;
	GetComponents<UStaticMeshComponent>(Meshes);
	return Meshes.Num();
}

int32 ARTSSelectionMember::GetVisibleVisualPartCount() const
{
	TArray<UStaticMeshComponent*> Meshes;
	GetComponents<UStaticMeshComponent>(Meshes);
	int32 Count = 0;
	for (const UStaticMeshComponent* Mesh : Meshes)
	{
		if (Mesh && Mesh->IsVisible())
		{
			++Count;
		}
	}
	return Count;
}

int32 ARTSSelectionMember::GetShadowCastingPartCount() const
{
	TArray<UStaticMeshComponent*> Meshes;
	GetComponents<UStaticMeshComponent>(Meshes);
	int32 Count = 0;
	for (const UStaticMeshComponent* Mesh : Meshes)
	{
		if (Mesh && Mesh->CastShadow)
		{
			++Count;
		}
	}
	return Count;
}

bool ARTSSelectionMember::IsClickVisibilityBlocked() const
{
	const UCapsuleComponent* Click = FindClickCapsule(*this);
	return Click && Click->GetCollisionResponseToChannel(ECC_Visibility) == ECR_Block;
}

void ARTSSelectionMember::SetCombatAlive(bool bAlive)
{
	bCombatAlive = bAlive;
}

void ARTSSelectionMember::NotifyCombatShot()
{
	ShotFlash = 1.0f;
}

void ARTSSelectionMember::NotifyCombatHit()
{
	HitFlash = 1.0f;
}

void ARTSSelectionMember::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!bCombatMember || !TeamMaterial)
	{
		return;
	}
	if (ShotFlash <= 0.0f && HitFlash <= 0.0f && !bFlashApplied)
	{
		return;
	}
	ShotFlash = FMath::Max(0.0f, ShotFlash - DeltaSeconds * 4.5f);
	HitFlash = FMath::Max(0.0f, HitFlash - DeltaSeconds * 6.0f);
	FLinearColor Color = BaseTeamColor;
	if (ShotFlash > 0.0f)
	{
		Color = FMath::Lerp(Color, FLinearColor(0.60f, 1.0f, 0.95f), ShotFlash * 0.90f);
	}
	if (HitFlash > 0.0f)
	{
		Color = FMath::Lerp(Color, FLinearColor(1.0f, 0.90f, 0.25f), HitFlash * 0.90f);
	}
	TeamMaterial->SetVectorParameterValue(ColorParameter, Color);
	bFlashApplied = ShotFlash > 0.0f || HitFlash > 0.0f;
	if (!bFlashApplied)
	{
		TeamMaterial->SetVectorParameterValue(ColorParameter, BaseTeamColor);
	}
}

FVector ARTSSelectionMember::GetSelectionAnchor() const
{
	return GetActorLocation() + FVector(0.0, 0.0, AnchorHeight);
}

bool ARTSSelectionMember::IsSelectionEligible() const
{
	if (!HasActorBegunPlay() || IsActorBeingDestroyed() || MemberKey.IsNone())
	{
		return false;
	}
	if (bCombatMember && (CombatFaction == ERTSCombatFaction::Enemy || !bCombatAlive))
	{
		return false;
	}
	return true;
}
