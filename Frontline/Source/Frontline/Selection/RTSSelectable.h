#pragma once

#include "CoreMinimal.h"
#include "UObject/Interface.h"
#include "RTSSelectable.generated.h"

class AActor;

UINTERFACE(meta = (CannotImplementInterfaceInBlueprint))
class FRONTLINE_API URTSSelectable : public UInterface
{
	GENERATED_BODY()
};

/** Native selection contract. Store the backing actor weakly; do not retain a raw interface across frames. */
class FRONTLINE_API IRTSSelectable
{
	GENERATED_BODY()

public:
	// Unique per member in the selection world, stable for its life and reproducible for fixtures.
	virtual FName GetSelectionMemberKey() const = 0;
	// Shared by group members; NAME_None is reserved for ungrouped candidates.
	virtual FName GetSelectionGroupKey() const = 0;
	virtual FVector GetSelectionAnchor() const = 0; // World space.
	virtual bool IsSelectionEligible() const = 0;

	// Bind AActor::OnDestroyed for explicit destruction and OnEndPlay for removal/teardown.
	// Treat the notifications as idempotent: explicit destruction can invoke both.
	virtual AActor* GetSelectionActor() = 0;
};
