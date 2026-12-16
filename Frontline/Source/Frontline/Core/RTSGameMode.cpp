// Copyright Epic Games, Inc. All Rights Reserved.

#include "RTSGameMode.h"

#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "Kismet/KismetSystemLibrary.h"
#include "../Combat/RTSCombatSimulation.h"
#include "../Selection/RTSSelectionMember.h"
#include "../Player/RTSCameraPawn.h"
#include "../Player/RTSPlayerController.h"

DEFINE_LOG_CATEGORY_STATIC(LogRTSEntry, Log, All);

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
		UKismetSystemLibrary::PrintString(this, Line, true, true, FLinearColor(1.0f, 0.88f, 0.42f), 3.0f, FName(TEXT("P02CombatEvent")));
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
	UKismetSystemLibrary::PrintString(this, Line, true, true, FLinearColor(0.45f, 0.95f, 1.0f), 2.5f, FName(TEXT("P02CombatSummary")));
}

void ARTSGameMode::SpawnBaselineSelectionFixture()
{
	UWorld* World = GetWorld();
	if (bBaselineSelectionFixtureSeeded || !World || !World->IsGameWorld()
		|| UWorld::RemovePIEPrefix(World->GetOutermost()->GetName()) != TEXT("/Game/Maps/Test_Baseline"))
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
		UKismetSystemLibrary::PrintString(World, TEXT("[P02-05] FAIL: combat simulation subsystem unavailable"), true, true);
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
	UKismetSystemLibrary::PrintString(World, SpawnReport, true, true, FLinearColor(0.45f, 0.95f, 1.0f), 5.0f, FName(TEXT("P02CombatSpawn")));
	if (!bSpawnPass)
	{
		UE_LOG(LogRTSEntry, Error, TEXT("%s"), *SpawnReport);
	}

	CombatSimulation = Simulation;
	LastPrintedCombatEventSequence = 0;
	CombatTelemetryTimer = 0.0f;
	LastPrintedOutcome = 0;
	Simulation->StartCombat(CombatEntryBufferSeconds);
}
