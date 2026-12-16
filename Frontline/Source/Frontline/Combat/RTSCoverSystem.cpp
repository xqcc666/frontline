#include "RTSCoverSystem.h"

#include "GameFramework/Actor.h"

void FRTSCombatCoverSystem::Reset()
{
	Segments.Reset();
}

void FRTSCombatCoverSystem::RegisterSegment(const FRTSCoverSegmentDef& Def)
{
	if (Def.SegmentId.IsNone())
	{
		return;
	}
	FRTSCoverSegment Segment;
	Segment.SegmentId = Def.SegmentId;
	Segment.AnchorActorName = Def.AnchorActorName;
	Segment.Kind = Def.Kind;
	Segment.Start = Def.Start;
	Segment.End = Def.End;
	const FVector Delta = Def.End - Def.Start;
	Segment.Length = Delta.Size2D();
	Segment.Tangent = Segment.Length > KINDA_SMALL_NUMBER ? Delta.GetSafeNormal2D() : FVector::ForwardVector;
	Segment.Center = (Def.Start + Def.End) * 0.5;
	Segment.ProtectNormal = Def.ProtectNormal.GetSafeNormal2D();
	if (Segment.ProtectNormal.IsNearlyZero())
	{
		Segment.ProtectNormal = FVector::CrossProduct(FVector::UpVector, Segment.Tangent).GetSafeNormal2D();
	}
	Segment.SlotOffset = FMath::Max(30.0f, Def.SlotOffset);
	Segment.Capacity = FMath::Max(1, Def.Capacity);
	Segment.DamageScale = FMath::Clamp(Def.DamageScale, 0.05f, 1.0f);
	Segment.SuppressionScale = FMath::Clamp(Def.SuppressionScale, 0.05f, 1.0f);
	const float Spacing = FMath::Max(0.0f, Def.SlotSpacing);
	const double HalfSpan = Segment.Length * 0.5;
	for (int32 SlotIndex = 0; SlotIndex < Segment.Capacity; ++SlotIndex)
	{
		FRTSCoverSlot Slot;
		const double Lateral = Segment.Capacity == 1
			? 0.0
			: (SlotIndex - (Segment.Capacity - 1) * 0.5) * Spacing;
		const double ClampedLateral = FMath::Clamp(Lateral, -FMath::Max(0.0, HalfSpan - 40.0), FMath::Max(0.0, HalfSpan - 40.0));
		Slot.Location = Segment.Center + Segment.Tangent * ClampedLateral + Segment.ProtectNormal * Segment.SlotOffset;
		Segment.Slots.Add(MoveTemp(Slot));
	}
	Segments.Add(MoveTemp(Segment));
}

int32 FRTSCombatCoverSystem::FindSegmentIndex(FName SegmentId) const
{
	if (SegmentId.IsNone())
	{
		return INDEX_NONE;
	}
	for (int32 Index = 0; Index < Segments.Num(); ++Index)
	{
		if (Segments[Index].SegmentId == SegmentId)
		{
			return Index;
		}
	}
	return INDEX_NONE;
}

const FRTSCoverSegment* FRTSCombatCoverSystem::GetSegment(int32 Index) const
{
	return Segments.IsValidIndex(Index) ? &Segments[Index] : nullptr;
}

void FRTSCombatCoverSystem::SetAnchor(int32 Index, AActor* Actor)
{
	if (Segments.IsValidIndex(Index))
	{
		Segments[Index].AnchorActor = Actor;
	}
}

bool FRTSCombatCoverSystem::IsSegmentEnabled(int32 Index) const
{
	return Segments.IsValidIndex(Index) && Segments[Index].bEnabled;
}

bool FRTSCombatCoverSystem::IsSegmentOperational(int32 Index) const
{
	if (!Segments.IsValidIndex(Index) || !Segments[Index].bEnabled)
	{
		return false;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	if (!Segment.AnchorActor.IsValid())
	{
		return false;
	}
	const AActor* Anchor = Segment.AnchorActor.Get();
	return Anchor && !Anchor->IsActorBeingDestroyed() && !Anchor->IsHidden();
}

bool FRTSCombatCoverSystem::SetSegmentEnabled(FName SegmentId, bool bEnabled)
{
	const int32 Index = FindSegmentIndex(SegmentId);
	if (Index == INDEX_NONE)
	{
		return false;
	}
	Segments[Index].bEnabled = bEnabled;
	return true;
}

bool FRTSCombatCoverSystem::IsSlotReservedByGroup(int32 Index, int32 SlotIndex, FName GroupKey) const
{
	if (!Segments.IsValidIndex(Index))
	{
		return false;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	if (!Segment.Slots.IsValidIndex(SlotIndex))
	{
		return false;
	}
	const FRTSCoverSlot& Slot = Segment.Slots[SlotIndex];
	return Slot.bReserved && Slot.GroupKey == GroupKey;
}

bool FRTSCombatCoverSystem::IsSlotReservedByOtherGroup(int32 Index, int32 SlotIndex, FName GroupKey) const
{
	if (!Segments.IsValidIndex(Index))
	{
		return false;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	if (!Segment.Slots.IsValidIndex(SlotIndex))
	{
		return false;
	}
	const FRTSCoverSlot& Slot = Segment.Slots[SlotIndex];
	return Slot.bReserved && Slot.GroupKey != GroupKey;
}

int32 FRTSCombatCoverSystem::NumFreeSlots(int32 Index, FName GroupKey) const
{
	if (!Segments.IsValidIndex(Index) || !IsSegmentOperational(Index))
	{
		return 0;
	}
	int32 Free = 0;
	for (const FRTSCoverSlot& Slot : Segments[Index].Slots)
	{
		if (!Slot.bReserved || Slot.GroupKey == GroupKey)
		{
			++Free;
		}
	}
	return Free;
}

int32 FRTSCombatCoverSystem::NumReservedSlots(int32 Index) const
{
	if (!Segments.IsValidIndex(Index))
	{
		return 0;
	}
	int32 Reserved = 0;
	for (const FRTSCoverSlot& Slot : Segments[Index].Slots)
	{
		if (Slot.bReserved)
		{
			++Reserved;
		}
	}
	return Reserved;
}

bool FRTSCombatCoverSystem::IsSegmentReservedByOtherGroup(int32 Index, FName GroupKey) const
{
	if (!Segments.IsValidIndex(Index))
	{
		return false;
	}
	for (const FRTSCoverSlot& Slot : Segments[Index].Slots)
	{
		if (Slot.bReserved && Slot.GroupKey != GroupKey)
		{
			return true;
		}
	}
	return false;
}

int32 FRTSCombatCoverSystem::FindNearestFreeSlot(int32 Index, FName GroupKey, const FVector& NearFeet) const
{
	if (!Segments.IsValidIndex(Index) || !IsSegmentOperational(Index))
	{
		return INDEX_NONE;
	}
	const TArray<FRTSCoverSlot>& Slots = Segments[Index].Slots;
	int32 BestSlot = INDEX_NONE;
	double BestDistance = TNumericLimits<double>::Max();
	for (int32 SlotIndex = 0; SlotIndex < Slots.Num(); ++SlotIndex)
	{
		const FRTSCoverSlot& Slot = Slots[SlotIndex];
		if (Slot.bReserved && Slot.GroupKey != GroupKey)
		{
			continue;
		}
		const double Dist = FVector::DistSquared2D(NearFeet, Slot.Location);
		if (Dist < BestDistance)
		{
			BestDistance = Dist;
			BestSlot = SlotIndex;
		}
	}
	return BestSlot;
}

bool FRTSCombatCoverSystem::ReserveSlot(int32 Index, int32 SlotIndex, FName GroupKey, FName UnitKey)
{
	if (!Segments.IsValidIndex(Index) || !IsSegmentOperational(Index) || GroupKey.IsNone() || UnitKey.IsNone())
	{
		return false;
	}
	FRTSCoverSegment& Segment = Segments[Index];
	if (!Segment.Slots.IsValidIndex(SlotIndex))
	{
		return false;
	}
	FRTSCoverSlot& Slot = Segment.Slots[SlotIndex];
	if (Slot.bReserved)
	{
		// Same group re-reserving is rejected too; callers release before reassigning.
		return false;
	}
	Slot.bReserved = true;
	Slot.GroupKey = GroupKey;
	Slot.UnitKey = UnitKey;
	return true;
}

bool FRTSCombatCoverSystem::ReleaseSlotByUnit(FName GroupKey, FName UnitKey, int32* OutSegmentIndex, int32* OutSlotIndex)
{
	for (int32 Index = 0; Index < Segments.Num(); ++Index)
	{
		FRTSCoverSegment& Segment = Segments[Index];
		for (int32 SlotIndex = 0; SlotIndex < Segment.Slots.Num(); ++SlotIndex)
		{
			FRTSCoverSlot& Slot = Segment.Slots[SlotIndex];
			if (Slot.bReserved && Slot.GroupKey == GroupKey && Slot.UnitKey == UnitKey)
			{
				Slot.bReserved = false;
				Slot.GroupKey = NAME_None;
				Slot.UnitKey = NAME_None;
				if (OutSegmentIndex)
				{
					*OutSegmentIndex = Index;
				}
				if (OutSlotIndex)
				{
					*OutSlotIndex = SlotIndex;
				}
				return true;
			}
		}
	}
	return false;
}

int32 FRTSCombatCoverSystem::ReleaseGroup(FName GroupKey, TArray<int32>* OutSegmentIndices)
{
	int32 Released = 0;
	for (int32 Index = 0; Index < Segments.Num(); ++Index)
	{
		FRTSCoverSegment& Segment = Segments[Index];
		bool bTouched = false;
		for (FRTSCoverSlot& Slot : Segment.Slots)
		{
			if (Slot.bReserved && Slot.GroupKey == GroupKey)
			{
				Slot.bReserved = false;
				Slot.GroupKey = NAME_None;
				Slot.UnitKey = NAME_None;
				++Released;
				bTouched = true;
			}
		}
		if (bTouched && OutSegmentIndices)
		{
			OutSegmentIndices->Add(Index);
		}
	}
	return Released;
}

int32 FRTSCombatCoverSystem::ReleaseSegment(int32 Index, TArray<FName>* OutReleasedUnits)
{
	if (!Segments.IsValidIndex(Index))
	{
		return 0;
	}
	int32 Released = 0;
	for (FRTSCoverSlot& Slot : Segments[Index].Slots)
	{
		if (Slot.bReserved)
		{
			if (OutReleasedUnits)
			{
				OutReleasedUnits->Add(Slot.UnitKey);
			}
			Slot.bReserved = false;
			Slot.GroupKey = NAME_None;
			Slot.UnitKey = NAME_None;
			++Released;
		}
	}
	return Released;
}

int32 FRTSCombatCoverSystem::CountGroupReserved(FName GroupKey) const
{
	int32 Count = 0;
	for (const FRTSCoverSegment& Segment : Segments)
	{
		for (const FRTSCoverSlot& Slot : Segment.Slots)
		{
			if (Slot.bReserved && Slot.GroupKey == GroupKey)
			{
				++Count;
			}
		}
	}
	return Count;
}

FVector FRTSCombatCoverSystem::GetSlotLocation(int32 Index, int32 SlotIndex) const
{
	if (!Segments.IsValidIndex(Index))
	{
		return FVector::ZeroVector;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	return Segment.Slots.IsValidIndex(SlotIndex) ? Segment.Slots[SlotIndex].Location : FVector::ZeroVector;
}

bool FRTSCombatCoverSystem::IsUnitWithinZone(int32 Index, const FVector& Feet) const
{
	if (!Segments.IsValidIndex(Index) || !IsSegmentOperational(Index))
	{
		return false;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	FVector Rel = Feet - Segment.Center;
	Rel.Z = 0.0;
	const double NormalOffset = FVector::DotProduct(Rel, Segment.ProtectNormal);
	const double TangentOffset = FVector::DotProduct(Rel, Segment.Tangent);
	return NormalOffset >= 40.0 && NormalOffset <= Segment.SlotOffset + 230.0
		&& FMath::Abs(TangentOffset) <= Segment.Length * 0.5 + 170.0;
}

bool FRTSCombatCoverSystem::IsDirectionProtected(int32 Index, const FVector& UnitFeet, const FVector& ThreatLocation) const
{
	if (!IsUnitWithinZone(Index, UnitFeet))
	{
		return false;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	FVector ToThreat = ThreatLocation - UnitFeet;
	ToThreat.Z = 0.0;
	const double Distance = ToThreat.Size();
	if (Distance < 1.0)
	{
		return false;
	}
	// Threat must be on the far side of the wall; flanking or same-side attacks get no reduction.
	return FVector::DotProduct(ToThreat / Distance, Segment.ProtectNormal) <= -0.25;
}

int32 FRTSCombatCoverSystem::ScoreSegment(int32 Index, FName GroupKey, const TArray<FVector>& UnitLocations, const TArray<FVector>& EnemyLocations) const
{
	if (!Segments.IsValidIndex(Index) || !IsSegmentOperational(Index))
	{
		return -1;
	}
	const FRTSCoverSegment& Segment = Segments[Index];
	if (UnitLocations.IsEmpty())
	{
		return -1;
	}
	TArray<bool> Free;
	Free.Init(false, Segment.Slots.Num());
	int32 FreeCount = 0;
	for (int32 SlotIndex = 0; SlotIndex < Segment.Slots.Num(); ++SlotIndex)
	{
		const FRTSCoverSlot& Slot = Segment.Slots[SlotIndex];
		Free[SlotIndex] = !Slot.bReserved || Slot.GroupKey == GroupKey;
		FreeCount += Free[SlotIndex] ? 1 : 0;
	}
	if (FreeCount <= 0)
	{
		return -1;
	}
	double Cost = 0.0;
	for (const FVector& UnitLocation : UnitLocations)
	{
		double Nearest = TNumericLimits<double>::Max();
		for (int32 SlotIndex = 0; SlotIndex < Segment.Slots.Num(); ++SlotIndex)
		{
			if (Free[SlotIndex])
			{
				Nearest = FMath::Min(Nearest, FVector::Dist2D(UnitLocation, Segment.Slots[SlotIndex].Location));
			}
		}
		if (Nearest == TNumericLimits<double>::Max())
		{
			return -1;
		}
		Cost += Nearest;
	}
	Cost /= UnitLocations.Num();
	bool bEnemyAcrossWall = false;
	const FVector SlotCenter = Segment.Center + Segment.ProtectNormal * Segment.SlotOffset;
	for (const FVector& EnemyLocation : EnemyLocations)
	{
		FVector ToEnemy = EnemyLocation - SlotCenter;
		ToEnemy.Z = 0.0;
		if (FVector::DotProduct(ToEnemy.GetSafeNormal2D(), Segment.ProtectNormal) <= -0.25)
		{
			bEnemyAcrossWall = true;
			break;
		}
	}
	if (bEnemyAcrossWall)
	{
		Cost -= 700.0;
	}
	// Prefer enough free slots for the whole group when distances are similar.
	if (FreeCount < UnitLocations.Num())
	{
		Cost += (UnitLocations.Num() - FreeCount) * 350.0;
	}
	return FMath::Max(0, FMath::RoundToInt(Cost));
}
