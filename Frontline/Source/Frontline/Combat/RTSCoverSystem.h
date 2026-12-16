#pragma once

#include "CoreMinimal.h"

class AActor;

/** Manually authored cover segment kinds. Each segment also carries its own protection scales. */
enum class ERTSCoverKind : uint8
{
	LowWall,
	HighWall,
	Container,
	VehicleBlock
};

/** Hand-authored cover segment definition aligned to an existing wall/structure actor. */
struct FRTSCoverSegmentDef
{
	FName SegmentId;
	FName AnchorActorName;
	ERTSCoverKind Kind = ERTSCoverKind::LowWall;
	/** Ground-level line along the wall face. */
	FVector Start = FVector::ZeroVector;
	FVector End = FVector::ZeroVector;
	/** Direction from the wall toward the protected side (normalized 2D). */
	FVector ProtectNormal = FVector::ForwardVector;
	/** Distance from the wall center line to the standing slot. */
	float SlotOffset = 175.0f;
	/** Spacing between slots along the wall. */
	float SlotSpacing = 300.0f;
	int32 Capacity = 1;
	/** Multiplier on incoming damage while protected from the threatening side. */
	float DamageScale = 0.5f;
	/** Multiplier on suppression/morale pressure while protected from the threatening side. */
	float SuppressionScale = 0.45f;
};

struct FRTSCoverSlot
{
	FVector Location = FVector::ZeroVector;
	FName GroupKey;
	FName UnitKey;
	bool bReserved = false;
};

struct FRTSCoverSegment
{
	FName SegmentId;
	FName AnchorActorName;
	TWeakObjectPtr<AActor> AnchorActor;
	ERTSCoverKind Kind = ERTSCoverKind::LowWall;
	FVector Start = FVector::ZeroVector;
	FVector End = FVector::ZeroVector;
	FVector Center = FVector::ZeroVector;
	FVector Tangent = FVector::ForwardVector;
	FVector ProtectNormal = FVector::ForwardVector;
	float Length = 0.0f;
	float SlotOffset = 175.0f;
	int32 Capacity = 1;
	float DamageScale = 0.5f;
	float SuppressionScale = 0.45f;
	bool bEnabled = true;
	TArray<FRTSCoverSlot> Slots;
};

/**
 * Pure cover helper (no UObject, no world mutation).
 * Owns hand-authored cover segments, exclusive group slot reservations and directional checks.
 * It never touches wall actors; it only holds weak anchors so invalidation can be detected.
 */
class FRTSCombatCoverSystem
{
public:
	void Reset();
	void RegisterSegment(const FRTSCoverSegmentDef& Def);

	int32 FindSegmentIndex(FName SegmentId) const;
	const FRTSCoverSegment* GetSegment(int32 Index) const;
	int32 NumSegments() const { return Segments.Num(); }

	void SetAnchor(int32 Index, AActor* Actor);
	bool IsSegmentOperational(int32 Index) const;
	bool IsSegmentEnabled(int32 Index) const;
	bool SetSegmentEnabled(FName SegmentId, bool bEnabled);

	bool IsSlotReservedByGroup(int32 Index, int32 SlotIndex, FName GroupKey) const;
	bool IsSlotReservedByOtherGroup(int32 Index, int32 SlotIndex, FName GroupKey) const;
	int32 NumFreeSlots(int32 Index, FName GroupKey) const;
	int32 NumReservedSlots(int32 Index) const;
	bool IsSegmentReservedByOtherGroup(int32 Index, FName GroupKey) const;

	int32 FindNearestFreeSlot(int32 Index, FName GroupKey, const FVector& NearFeet) const;
	bool ReserveSlot(int32 Index, int32 SlotIndex, FName GroupKey, FName UnitKey);
	bool ReleaseSlotByUnit(FName GroupKey, FName UnitKey, int32* OutSegmentIndex = nullptr, int32* OutSlotIndex = nullptr);
	int32 ReleaseGroup(FName GroupKey, TArray<int32>* OutSegmentIndices = nullptr);
	int32 ReleaseSegment(int32 Index, TArray<FName>* OutReleasedUnits = nullptr);
	int32 CountGroupReserved(FName GroupKey) const;

	FVector GetSlotLocation(int32 Index, int32 SlotIndex) const;
	bool IsUnitWithinZone(int32 Index, const FVector& Feet) const;
	/** True when the threat lies across the wall from the protected side (directional protection). */
	bool IsDirectionProtected(int32 Index, const FVector& UnitFeet, const FVector& ThreatLocation) const;
	/** Lower is better; negative means no usable free slot (segment unavailable). */
	int32 ScoreSegment(int32 Index, FName GroupKey, const TArray<FVector>& UnitLocations, const TArray<FVector>& EnemyLocations) const;

private:
	TArray<FRTSCoverSegment> Segments;
};
