#pragma once

#include "CoreMinimal.h"
#include "../Combat/RTSCombatSimulation.h"

class AHUD;
class APlayerController;

// Canvas presentation; the controller owns input and selection state.
namespace RTSSelectionHUD
{
	enum class EMapHit : uint8 { Outside, Frame, Ground };
	EMapHit HitTacticalMap(const APlayerController& Player, const FVector2D& Cursor, FVector2D* OutWorld = nullptr);
	void DrawRing(AHUD& HUD, const APlayerController& Player, const AActor& Actor);
	void DrawMarquee(AHUD& HUD, const FBox2D& Box);
	void DrawCount(AHUD& HUD, int32 Groups, int32 Members, int32 Height);
	void DrawOrderMarker(AHUD& HUD, const APlayerController& Player, const FVector& WorldLocation, float Alpha, float Age, const FString& Label);
	void DrawInvalidMarker(AHUD& HUD, const FVector2D& ScreenPosition, float Alpha, float Age);
	void DrawOrderNotice(AHUD& HUD, const FString& Label, const FLinearColor& Accent, float Alpha, int32 Width, int32 Height);
	void DrawTacticalBar(AHUD& HUD, const FString& FormationLabel, int32 BoundSlots, int32 Width, int32 Height);
	void DrawOrderQueueHUD(AHUD& HUD, const APlayerController& Player, const TArray<FName>& SelectedGroups, int32 Width, int32 Height);
	void DrawCombatHUD(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const TArray<FRTSCombatEvent>& Events, const TArray<FName>& SelectedGroups, const FRTSCombatTuning& Tuning, int32 Width, int32 Height);
}
