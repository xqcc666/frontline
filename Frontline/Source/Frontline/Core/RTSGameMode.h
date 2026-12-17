// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "GameFramework/GameModeBase.h"
#include "../Combat/RTSCaptureRules.h"
#include "RTSGameMode.generated.h"

class URTSCombatSimulation;

UCLASS()
class FRONTLINE_API ARTSGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ARTSGameMode();
	virtual void Tick(float DeltaSeconds) override;

	// P6 outpost exterior drive hooks (plain C++, non-reflected; adds no GameMode state).
	// OpenAlpha: 0 = door fully closed (blocks WorldStatic), 1 = panel fully lowered below ground (passable); lamps follow Alpha.
	static AActor* FindCampaignOutpost(const UObject* WorldContextObject);
	static bool ApplyCampaignOutpostDoor(AActor* Outpost, float OpenAlpha);
	static bool SetCampaignOutpostDoorOpen(const UObject* WorldContextObject, float OpenAlpha);
	static float GetCampaignOutpostDoorOpen(const UObject* WorldContextObject);

protected:
	virtual void StartPlay() override;

private:
	void SpawnBaselineSelectionFixture();
	void SpawnCombatScenario();
	FRTSCaptureConfig BuildCaptureConfig() const;
	FRTSCampaignConfig BuildCampaignConfig() const;
	void PrintCombatEventSummary() const;
	void PrintCombatSnapshot(const TCHAR* Context) const;

	// Centralized P4 capture tuning (A relay center/radius, capture duration, score rate, goal, match clock, slot).
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	FVector CaptureCenter = FVector(-1068.0, -1230.0, 0.0);
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	float CaptureRadius = 520.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	float CaptureDurationSeconds = 6.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	float CaptureScorePerSecond = 1.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	float CaptureGoalScore = 30.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	float CaptureMatchSeconds = 120.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Capture")
	float CaptureTickSeconds = 0.1f;

	// Campaign mission tuning (south E evacuation + timers; A relay reuses the capture tuning above).
	UPROPERTY(EditDefaultsOnly, Category="RTS|Campaign")
	FVector EvacCenter = FVector(-1068.0, -4000.0, 0.0);
	UPROPERTY(EditDefaultsOnly, Category="RTS|Campaign")
	float EvacRadius = 700.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Campaign")
	float CampaignMatchSeconds = 180.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Campaign")
	float CampaignDefendSeconds = 15.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Campaign")
	float CampaignEvacSeconds = 2.0f;
	UPROPERTY(EditDefaultsOnly, Category="RTS|Campaign")
	int32 CampaignEvacRequiredUnits = 3;

	bool bBaselineSelectionFixtureSeeded = false;
	bool bCombatFixtureSeeded = false;
	TWeakObjectPtr<URTSCombatSimulation> CombatSimulation;
	int32 LastPrintedCombatEventSequence = 0;
	float CombatTelemetryTimer = 0.0f;
	int32 LastPrintedOutcome = 0;
};
