// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "GameFramework/GameModeBase.h"
#include "RTSGameMode.generated.h"

class URTSCombatSimulation;

UCLASS()
class FRONTLINE_API ARTSGameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ARTSGameMode();
	virtual void Tick(float DeltaSeconds) override;

protected:
	virtual void StartPlay() override;

private:
	void SpawnBaselineSelectionFixture();
	void SpawnCombatScenario();
	void PrintCombatEventSummary() const;
	void PrintCombatSnapshot(const TCHAR* Context) const;

	bool bBaselineSelectionFixtureSeeded = false;
	bool bCombatFixtureSeeded = false;
	TWeakObjectPtr<URTSCombatSimulation> CombatSimulation;
	int32 LastPrintedCombatEventSequence = 0;
	float CombatTelemetryTimer = 0.0f;
	int32 LastPrintedOutcome = 0;
};
