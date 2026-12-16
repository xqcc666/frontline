#include "RTSSelectionHUD.h"

#include "Engine/Engine.h"
#include "Engine/World.h"
#include "GameFramework/HUD.h"
#include "GameFramework/PlayerController.h"
#include "../Squads/RTSSquadMovementSubsystem.h"

namespace
{
	const FLinearColor Mint(0.28f, 1.0f, 0.72f);
	const FLinearColor Ink(0.015f, 0.032f, 0.048f, 0.94f);
	const FLinearColor CombatBlue(0.04f, 0.43f, 1.0f);
	const FLinearColor CombatCyan(0.03f, 0.88f, 0.95f);
	const FLinearColor CombatRed(1.0f, 0.10f, 0.06f);
	const FLinearColor CombatAmber(1.0f, 0.66f, 0.18f);

	FLinearColor CombatGroupColor(FName GroupKey, ERTSCombatFaction Faction)
	{
		const FString Key = GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1"))) { return CombatBlue; }
		if (Key.EndsWith(TEXT("G3"))) { return CombatCyan; }
		if (Key.EndsWith(TEXT("G2"))) { return CombatRed; }
		return Faction == ERTSCombatFaction::Enemy ? CombatRed : CombatCyan;
	}

	const FRTSCombatUnitSnapshot* FindCombatUnit(const FRTSCombatSnapshot& Snapshot, FName Key)
	{
		if (Key.IsNone())
		{
			return nullptr;
		}
		for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
		{
			if (Unit.UnitKey == Key)
			{
				return &Unit;
			}
		}
		return nullptr;
	}

	FString ShortCombatKey(FName Key)
	{
		FString Text = Key.ToString();
		Text.RemoveFromStart(TEXT("P02_Combat_"));
		Text.RemoveFromStart(TEXT("P02_"));
		return Text;
	}

	void DrawCombatRing(AHUD& HUD, const FVector2D& Center, float Radius, const FLinearColor& Color, float Thickness, int32 Segments = 20)
	{
		if (Radius <= 1.0f)
		{
			return;
		}
		FVector2D Previous(Center.X + Radius, Center.Y);
		for (int32 Index = 1; Index <= Segments; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			const FVector2D Next(Center.X + FMath::Cos(Angle) * Radius, Center.Y + FMath::Sin(Angle) * Radius);
			HUD.DrawLine(Previous.X, Previous.Y, Next.X, Next.Y, Color, Thickness);
			Previous = Next;
		}
	}

	FString SquadDisplayName(FName GroupKey)
	{
		const FString Key = GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1"))) { return TEXT("G1 蓝队"); }
		if (Key.EndsWith(TEXT("G3"))) { return TEXT("G3 青队"); }
		if (Key.EndsWith(TEXT("G2"))) { return TEXT("G2 红队"); }
		return Key;
	}

	struct FHudCoverSegment
	{
		FName Id;
		FString Label;
		FVector Anchor = FVector::ZeroVector;
		TArray<FVector> Slots;
	};

	FHudCoverSegment MakeHudCoverSegment(FName Id, const FVector& Start, const FVector& End, const FVector& Normal, float SlotOffset, float Spacing, int32 Capacity)
	{
		FHudCoverSegment Out;
		Out.Id = Id;
		Out.Label = Id.ToString();
		const FVector Delta = End - Start;
		const double Length = Delta.Size2D();
		const FVector Tangent = Length > KINDA_SMALL_NUMBER ? Delta.GetSafeNormal2D() : FVector::ForwardVector;
		const FVector Center = (Start + End) * 0.5;
		FVector ProtectNormal = Normal.GetSafeNormal2D();
		if (ProtectNormal.IsNearlyZero())
		{
			ProtectNormal = FVector::CrossProduct(FVector::UpVector, Tangent).GetSafeNormal2D();
		}
		Out.Anchor = Center + ProtectNormal * SlotOffset;
		const double HalfSpan = Length * 0.5;
		for (int32 SlotIndex = 0; SlotIndex < Capacity; ++SlotIndex)
		{
			const double Lateral = Capacity == 1 ? 0.0 : (SlotIndex - (Capacity - 1) * 0.5) * Spacing;
			const double ClampedLateral = FMath::Clamp(Lateral, -FMath::Max(0.0, HalfSpan - 40.0), FMath::Max(0.0, HalfSpan - 40.0));
			Out.Slots.Add(Center + Tangent * ClampedLateral + ProtectNormal * SlotOffset);
		}
		return Out;
	}

	const TArray<FHudCoverSegment>& GetHudCoverSegments()
	{
		static const TArray<FHudCoverSegment> Segments = []() -> TArray<FHudCoverSegment>
		{
			TArray<FHudCoverSegment> Out;
			// Mirrors URTSCombatSimulation::InitializeCoverSegments; same authored Test_Combat cover points.
			const double WallYaw = FMath::DegreesToRadians(-60.26);
			const FVector WallTangent(FMath::Cos(WallYaw), FMath::Sin(WallYaw), 0.0);
			const FVector WallNormal(-WallTangent.Y, WallTangent.X, 0.0);
			const FVector WallCenter(-1186.5, -63.7, 0.0);
			const FVector WallStart = WallCenter - WallTangent * 450.0;
			const FVector WallEnd = WallCenter + WallTangent * 450.0;
			Out.Add(MakeHudCoverSegment(FName(TEXT("Wall_Main_E")), WallStart, WallEnd, WallNormal, 210.0f, 300.0f, 3));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Wall_Main_W")), WallStart, WallEnd, -WallNormal, 210.0f, 300.0f, 3));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Container_Azure_A_S")), FVector(-3030.0, -2415.0, 0.0), FVector(-2570.0, -2415.0, 0.0), FVector(0.0, -1.0, 0.0), 185.0f, 280.0f, 2));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Container_Amber_B_S")), FVector(-2980.0, -1910.0, 0.0), FVector(-2620.0, -1910.0, 0.0), FVector(0.0, -1.0, 0.0), 185.0f, 280.0f, 1));
			Out.Add(MakeHudCoverSegment(FName(TEXT("Tank_Main_E")), FVector(220.0, -1290.0, 0.0), FVector(220.0, -1010.0, 0.0), FVector(1.0, 0.0, 0.0), 185.0f, 280.0f, 1));
			return Out;
		}();
		return Segments;
	}

	void DrawWorldTag(AHUD& HUD, UFont* Font, const FString& Text, const FVector2D& Screen, const FLinearColor& Color, float Scale, bool bCenter)
	{
		if (!Font || Text.IsEmpty())
		{
			return;
		}
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Text, TextW, TextH, Font, Scale);
		const float X = bCenter ? Screen.X - TextW * 0.5f : Screen.X;
		const float Y = Screen.Y;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.74f), X - 4.0f * Scale, Y - 2.0f * Scale, TextW + 8.0f * Scale, TextH + 4.0f * Scale);
		HUD.DrawText(Text, Color, X, Y, Font, Scale);
	}

	void DrawCombatCoverPoints(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const TArray<FName>& SelectedGroups, int32 Width, int32 Height, float Scale)
	{
		if (SelectedGroups.IsEmpty() || Width <= 0 || Height <= 0)
		{
			return;
		}
		TSet<FName> Selected;
		bool bHasFriendlySelection = false;
		for (FName Group : SelectedGroups)
		{
			Selected.Add(Group);
			for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
			{
				if (Squad.GroupKey == Group && Squad.Faction == ERTSCombatFaction::Friendly)
				{
					bHasFriendlySelection = true;
					break;
				}
			}
		}
		if (!bHasFriendlySelection)
		{
			return;
		}

		TSet<FName> SelectedCoverSegments;
		TSet<FName> ReservedSegments;
		for (const FRTSCombatSquadSnapshot& Squad : Snapshot.Squads)
		{
			if (Squad.Faction != ERTSCombatFaction::Friendly || !Squad.bCoverReserved || Squad.CoverSegmentId.IsNone())
			{
				continue;
			}
			ReservedSegments.Add(Squad.CoverSegmentId);
			if (Selected.Contains(Squad.GroupKey))
			{
				SelectedCoverSegments.Add(Squad.CoverSegmentId);
			}
		}

		UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
		const float TagScale = 0.60f * Scale;
		for (const FHudCoverSegment& Segment : GetHudCoverSegments())
		{
			const bool bSelectedReserved = SelectedCoverSegments.Contains(Segment.Id);
			const bool bOtherReserved = ReservedSegments.Contains(Segment.Id) && !bSelectedReserved;
			const FLinearColor SegmentColor = bSelectedReserved ? Mint : (bOtherReserved ? CombatAmber : FLinearColor(0.58f, 0.78f, 0.88f));
			int32 OccupiedCount = 0;
			for (int32 SlotIndex = 0; SlotIndex < Segment.Slots.Num(); ++SlotIndex)
			{
				const FRTSCombatUnitSnapshot* Occupant = nullptr;
				for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
				{
					if (Unit.bAlive && Unit.CoverSegmentId == Segment.Id && Unit.CoverSlotIndex == SlotIndex)
					{
						Occupant = &Unit;
						break;
					}
				}
				if (Occupant && Occupant->bInCover)
				{
					++OccupiedCount;
				}
				FVector2D Point;
				if (!Player.ProjectWorldLocationToScreen(Segment.Slots[SlotIndex] + FVector(0.0, 0.0, 6.0), Point))
				{
					continue;
				}
				if (Point.X < -40.0 || Point.Y < -40.0 || Point.X > Width + 40.0 || Point.Y > Height + 40.0)
				{
					continue;
				}
				FLinearColor SlotColor = SegmentColor;
				if (Occupant)
				{
					if (Occupant->bInCover && Occupant->bCoverDirectionProtected) { SlotColor = FLinearColor(0.30f, 1.0f, 0.56f); }
					else if (Occupant->bInCover) { SlotColor = CombatCyan; }
					else if (Occupant->bCoverMoving) { SlotColor = CombatAmber; }
				}
				const float Radius = (Occupant || bSelectedReserved ? 14.0f : 9.0f) * Scale;
				DrawCombatRing(HUD, Point, Radius, FLinearColor(Ink.R, Ink.G, Ink.B, 0.86f), 4.0f * Scale, 16);
				DrawCombatRing(HUD, Point, Radius, SlotColor, 2.0f * Scale, 16);
				HUD.DrawRect(SlotColor, Point.X - 2.0f * Scale, Point.Y - 2.0f * Scale, 4.0f * Scale, 4.0f * Scale);
			}

			FVector2D AnchorScreen;
			if (Font && Player.ProjectWorldLocationToScreen(Segment.Anchor + FVector(0.0, 0.0, 95.0), AnchorScreen)
				&& AnchorScreen.X > 20.0 && AnchorScreen.Y > 20.0 && AnchorScreen.X < Width - 20.0 && AnchorScreen.Y < Height - 20.0)
			{
				FString Label = FString::Printf(TEXT("掩体 %s · %d槽"), *Segment.Label, Segment.Slots.Num());
				if (bSelectedReserved)
				{
					Label = FString::Printf(TEXT("掩体 %s · 预订 %d槽 · 到位 %d"), *Segment.Label, Segment.Slots.Num(), OccupiedCount);
				}
				DrawWorldTag(HUD, Font, Label, AnchorScreen, FLinearColor(SegmentColor.R, SegmentColor.G, SegmentColor.B, 0.96f), TagScale, true);
			}
		}
	}

	struct FCommandStatusLine
	{
		FString Text;
		FLinearColor Color;
	};

	void DrawCombatCommandPanel(AHUD& HUD, UFont* Font, const FRTSCombatSnapshot& Snapshot, const TArray<FName>& SelectedGroups, const FRTSCombatTuning& Tuning, float Scale, int32 Width, int32 Height)
	{
		if (!Font || Width <= 0 || Height <= 0)
		{
			return;
		}
		TArray<FCommandStatusLine> Lines;
		Lines.Add({TEXT("友队指令  ·  C 找掩体  ·  R 撤退"), FLinearColor(0.86f, 0.97f, 1.0f, 0.98f)});
		TSet<FName> Seen;
		bool bAnySquad = false;
		for (FName Group : SelectedGroups)
		{
			if (Seen.Contains(Group))
			{
				continue;
			}
			Seen.Add(Group);
			const FRTSCombatSquadSnapshot* Squad = nullptr;
			for (const FRTSCombatSquadSnapshot& Entry : Snapshot.Squads)
			{
				if (Entry.GroupKey == Group)
				{
					Squad = &Entry;
					break;
				}
			}
			if (!Squad || Squad->Faction != ERTSCombatFaction::Friendly)
			{
				continue;
			}
			bAnySquad = true;
			const FLinearColor GroupColor = CombatGroupColor(Squad->GroupKey, Squad->Faction);
			const FLinearColor BrightGroup = FMath::Lerp(GroupColor, FLinearColor::White, 0.42f);
			Lines.Add({FString::Printf(TEXT("%s  ·  存活 %d/%d"), *SquadDisplayName(Squad->GroupKey), Squad->AliveCount, Squad->TotalCount), BrightGroup});

			int32 InCoverCount = 0;
			int32 DirectionProtectedCount = 0;
			int32 MovingCount = 0;
			for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
			{
				if (!Unit.bAlive || Unit.GroupKey != Squad->GroupKey)
				{
					continue;
				}
				if (Unit.bInCover)
				{
					++InCoverCount;
					if (Unit.bCoverDirectionProtected)
					{
						++DirectionProtectedCount;
					}
				}
				if (Unit.bCoverMoving)
				{
					++MovingCount;
				}
			}

			FString Condition;
			FLinearColor PressureColor(0.90f, 0.95f, 1.0f, 0.96f);
			if (Squad->bMoraleBroken)
			{
				Condition = TEXT("  ·  士气崩溃");
				PressureColor = FLinearColor(1.0f, 0.46f, 0.38f, 1.0f);
			}
			else if (Squad->bRetreating)
			{
				Condition = TEXT("  ·  撤退中");
				PressureColor = CombatAmber;
			}
			else if (Squad->bSuppressed)
			{
				Condition = TEXT("  ·  受压制");
				PressureColor = CombatAmber;
			}
			Lines.Add({FString::Printf(TEXT("小队压制 %.0f%%  ·  士气 %.0f%%%s"), Squad->Suppression, Squad->Morale, *Condition), PressureColor});

			const FString CoverName = Squad->CoverSegmentId.IsNone() ? FString(TEXT("无")) : Squad->CoverSegmentId.ToString();
			FString CoverLine = FString::Printf(TEXT("掩体 %s  ·  预订 %d 槽  ·  实际受保护人数 %d/%d"), *CoverName, Squad->CoverReservedSlots, InCoverCount, Squad->AliveCount);
			if (InCoverCount > 0 && DirectionProtectedCount != InCoverCount)
			{
				CoverLine += FString::Printf(TEXT("（朝向有效 %d）"), DirectionProtectedCount);
			}
			if (MovingCount > 0)
			{
				CoverLine += FString::Printf(TEXT("  ·  移动中 %d"), MovingCount);
			}
			const FLinearColor CoverColor = Squad->bCoverReserved ? FLinearColor(0.78f, 1.0f, 0.92f, 0.98f) : FLinearColor(0.72f, 0.82f, 0.88f, 0.94f);
			Lines.Add({CoverLine, CoverColor});

			FString RetreatLine;
			FLinearColor RetreatColor(0.80f, 0.90f, 0.96f, 0.96f);
			switch (Squad->RetreatPhase)
			{
			case ERTSCombatRetreatPhase::Moving:
				RetreatLine = FString::Printf(TEXT("撤退恢复 未开始  ·  撤退移动中（%.0fs 尝试 %d 失败 %d）"), Tuning.RetreatTimeoutSeconds, Squad->RetreatAttempts, Squad->RetreatFailures);
				RetreatColor = CombatAmber;
				break;
			case ERTSCombatRetreatPhase::RetryCooldown:
				RetreatLine = FString::Printf(TEXT("撤退恢复 重试冷却 %.1fs  ·  失败 %d"), Squad->RetreatCooldown, Squad->RetreatFailures);
				RetreatColor = FLinearColor(1.0f, 0.56f, 0.36f, 0.98f);
				break;
			case ERTSCombatRetreatPhase::Recovering:
				RetreatLine = FString::Printf(TEXT("撤退恢复 恢复中  ·  安全 %.1f/%.1fs"), Squad->SafeSeconds, Tuning.SafeRecoverySeconds);
				RetreatColor = FLinearColor(0.34f, 1.0f, 0.62f, 0.98f);
				break;
			default:
				if (Squad->RetreatCooldown > 0.0f)
				{
					RetreatLine = FString::Printf(TEXT("撤退恢复 已完成  ·  冷却 %.1fs"), Squad->RetreatCooldown);
					RetreatColor = FLinearColor(0.72f, 0.92f, 0.86f, 0.96f);
				}
				else if (Squad->bRetreating)
				{
					RetreatLine = TEXT("撤退恢复 撤退中");
					RetreatColor = CombatAmber;
				}
				else
				{
					RetreatLine = TEXT("撤退恢复 无  ·  可按 R 撤退");
				}
				break;
			}
			Lines.Add({RetreatLine, RetreatColor});
		}
		if (!bAnySquad)
		{
			Lines.Add({TEXT("未选中有效友队 · 左键点击友方小队"), FLinearColor(0.72f, 0.82f, 0.88f, 0.94f)});
		}

		const float TextScale = 0.72f * Scale;
		float MaxTextW = 0.0f, LineH = 0.0f;
		for (const FCommandStatusLine& Line : Lines)
		{
			float TextW = 0.0f, TextH = 0.0f;
			HUD.GetTextSize(Line.Text, TextW, TextH, Font, TextScale);
			MaxTextW = FMath::Max(MaxTextW, TextW);
			LineH = FMath::Max(LineH, TextH);
		}
		const float PadX = 12.0f * Scale;
		const float PadY = 9.0f * Scale;
		const float RowGap = 3.5f * Scale;
		const float PanelW = MaxTextW + 2.0f * PadX;
		const float PanelH = 2.0f * PadY + LineH * Lines.Num() + RowGap * FMath::Max(0, Lines.Num() - 1);
		const float CountScale = FMath::Clamp(Height / 740.0f, 0.95f, 1.8f);
		const float PanelX = 18.0f * CountScale;
		const float PanelY = 78.0f * CountScale;
		if (PanelY + PanelH > Height - 110.0f * Scale)
		{
			return;
		}
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.84f), PanelX, PanelY, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.92f), PanelX, PanelY, 3.0f * Scale, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.55f), PanelX, PanelY, PanelW, 1.5f * Scale);
		float CursorY = PanelY + PadY;
		for (const FCommandStatusLine& Line : Lines)
		{
			HUD.DrawText(Line.Text, Line.Color, PanelX + PadX, CursorY, Font, TextScale);
			CursorY += LineH + RowGap;
		}
	}
}

void RTSSelectionHUD::DrawRing(AHUD& HUD, const APlayerController& Player, const AActor& Actor)
{
	constexpr int32 Segments = 28;
	const FBox Bounds = Actor.GetComponentsBoundingBox(true);
	if (!Bounds.IsValid)
	{
		return;
	}
	const FVector Extent = Bounds.GetExtent();
	const double Radius = FMath::Clamp(FMath::Max(Extent.X, Extent.Y) + 20.0, 55.0, 240.0);
	const FVector Base(Bounds.GetCenter().X, Bounds.GetCenter().Y, Bounds.Min.Z + 8.0);
	FVector2D Points[Segments];
	for (int32 Index = 0; Index < Segments; ++Index)
	{
		const double Angle = 2.0 * PI * Index / Segments;
		if (!Player.ProjectWorldLocationToScreen(Base + Radius * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0), Points[Index]))
		{
			return;
		}
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const FVector2D& A = Points[Index];
			const FVector2D& B = Points[(Index + 1) % Segments];
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Ink : Mint, Pass == 0 ? 5.0f : 2.5f);
		}
	}
}

void RTSSelectionHUD::DrawMarquee(AHUD& HUD, const FBox2D& Box)
{
	const FVector2D Size = Box.GetSize();
	HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.15f), Box.Min.X, Box.Min.Y, Size.X, Size.Y);
	HUD.DrawLine(Box.Min.X, Box.Min.Y, Box.Max.X, Box.Min.Y, Mint, 2.0f);
	HUD.DrawLine(Box.Max.X, Box.Min.Y, Box.Max.X, Box.Max.Y, Mint, 2.0f);
	HUD.DrawLine(Box.Max.X, Box.Max.Y, Box.Min.X, Box.Max.Y, Mint, 2.0f);
	HUD.DrawLine(Box.Min.X, Box.Max.Y, Box.Min.X, Box.Min.Y, Mint, 2.0f);
}

void RTSSelectionHUD::DrawCount(AHUD& HUD, int32 Groups, int32 Members, int32 Height)
{
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Height <= 0)
	{
		return;
	}
	const FString Label = FText::Format(NSLOCTEXT("RTSSelection", "Count", "已选  {0} 队  ·  {1} 人"), Groups, Members).ToString();
	const float Scale = FMath::Clamp(Height / 740.0f, 0.95f, 1.8f);
	float TextW = 0.0f, TextH = 0.0f;
	HUD.GetTextSize(Label, TextW, TextH, Font, Scale);
	const float X = 18.0f * Scale;
	const float Y = 18.0f * Scale;
	const float Padding = 13.0f * Scale;
	HUD.DrawRect(Ink, X, Y, TextW + 2.0f * Padding, TextH + 18.0f * Scale);
	HUD.DrawRect(Groups > 0 ? Mint : FLinearColor(0.42f, 0.61f, 0.70f), X, Y, 3.0f * Scale, TextH + 18.0f * Scale);
	HUD.DrawText(Label, FLinearColor::White, X + Padding, Y + 8.0f * Scale, Font, Scale);
}

void RTSSelectionHUD::DrawOrderMarker(AHUD& HUD, const APlayerController& Player, const FVector& WorldLocation, float Alpha, float Age, const FString& Label)
{
	constexpr int32 Segments = 36;
	const FLinearColor Accent(0.30f, 1.0f, 0.80f, Alpha);
	const FLinearColor Dark(Ink.R, Ink.G, Ink.B, Ink.A * Alpha);
	const FVector Base = WorldLocation + FVector(0.0, 0.0, 6.0);
	const float Pop = FMath::Clamp(Age / 0.12f, 0.0f, 1.0f);
	const double Radius = FMath::Lerp(62.0, 108.0, static_cast<double>(Pop));
	FVector2D Ring[Segments];
	for (int32 Index = 0; Index < Segments; ++Index)
	{
		const double Angle = 2.0 * PI * Index / Segments;
		if (!Player.ProjectWorldLocationToScreen(Base + Radius * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0), Ring[Index]))
		{
			return;
		}
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const FVector2D& A = Ring[Index];
			const FVector2D& B = Ring[(Index + 1) % Segments];
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Dark : Accent, Pass == 0 ? 7.0f : 3.0f);
		}
	}
	// Quick expanding ripple confirms the fresh click without staying busy.
	if (Age < 0.42f)
	{
		const float RippleAlpha = FMath::Clamp(1.0f - Age / 0.42f, 0.0f, 1.0f) * Alpha;
		const double Ripple = 112.0 + 115.0 * static_cast<double>(Age) / 0.42;
		FVector2D RippleRing[Segments];
		bool bRipple = true;
		for (int32 Index = 0; Index < Segments && bRipple; ++Index)
		{
			const double Angle = 2.0 * PI * Index / Segments;
			bRipple = Player.ProjectWorldLocationToScreen(Base + Ripple * FVector(FMath::Cos(Angle), FMath::Sin(Angle), 0.0), RippleRing[Index]);
		}
		if (bRipple)
		{
			const FLinearColor RippleColor(Accent.R, Accent.G, Accent.B, RippleAlpha);
			for (int32 Index = 0; Index < Segments; ++Index)
			{
				const FVector2D& A = RippleRing[Index];
				const FVector2D& B = RippleRing[(Index + 1) % Segments];
				HUD.DrawLine(A.X, A.Y, B.X, B.Y, RippleColor, 2.0f);
			}
		}
	}
	FVector2D Center;
	if (!Player.ProjectWorldLocationToScreen(Base, Center))
	{
		return;
	}
	// Center cross and a short vertical pin make the landing point readable from the RTS camera.
	HUD.DrawLine(Center.X - 18.0f, Center.Y, Center.X + 18.0f, Center.Y, Dark, 6.0f);
	HUD.DrawLine(Center.X, Center.Y - 18.0f, Center.X, Center.Y + 18.0f, Dark, 6.0f);
	HUD.DrawLine(Center.X - 18.0f, Center.Y, Center.X + 18.0f, Center.Y, Accent, 3.0f);
	HUD.DrawLine(Center.X, Center.Y - 18.0f, Center.X, Center.Y + 18.0f, Accent, 3.0f);
	FVector2D Top;
	if (Player.ProjectWorldLocationToScreen(Base + FVector(0.0, 0.0, 185.0), Top))
	{
		HUD.DrawLine(Center.X, Center.Y, Top.X, Top.Y, Dark, 7.0f);
		HUD.DrawLine(Center.X, Center.Y, Top.X, Top.Y, Accent, 3.0f);
		const float Diamond = 11.0f;
		const FVector2D Tips[4] = {FVector2D(Top.X, Top.Y - Diamond), FVector2D(Top.X + Diamond, Top.Y), FVector2D(Top.X, Top.Y + Diamond), FVector2D(Top.X - Diamond, Top.Y)};
		for (int32 Pass = 0; Pass < 2; ++Pass)
		{
			for (int32 Index = 0; Index < 4; ++Index)
			{
				const FVector2D& A = Tips[Index];
				const FVector2D& B = Tips[(Index + 1) % 4];
				HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Dark : Accent, Pass == 0 ? 6.0f : 2.5f);
			}
		}
	}
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	int32 Width = 0, Height = 0;
	Player.GetViewportSize(Width, Height);
	if (Font && !Label.IsEmpty() && Width > 0 && Height > 0)
	{
		const float Scale = FMath::Clamp(Height / 1050.0f, 0.8f, 1.35f);
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Label, TextW, TextH, Font, Scale);
		const float X = Center.X - TextW * 0.5f;
		const float Y = Center.Y + 26.0f * Scale;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.80f * Alpha), X - 8.0f * Scale, Y - 3.0f * Scale, TextW + 16.0f * Scale, TextH + 6.0f * Scale);
		HUD.DrawText(Label, FLinearColor(1.0f, 1.0f, 1.0f, Alpha), X, Y, Font, Scale);
	}
}

void RTSSelectionHUD::DrawInvalidMarker(AHUD& HUD, const FVector2D& ScreenPosition, float Alpha, float Age)
{
	const FLinearColor Accent(1.0f, 0.24f, 0.18f, Alpha);
	const FLinearColor Dark(Ink.R, Ink.G, Ink.B, Ink.A * Alpha);
	const float Grow = FMath::Clamp(Age * 36.0f, 0.0f, 5.0f);
	const float Arm = 13.0f + Grow;
	const float RingRadius = 25.0f + Grow;
	constexpr int32 Segments = 24;
	FVector2D Ring[Segments];
	for (int32 Index = 0; Index < Segments; ++Index)
	{
		const double Angle = 2.0 * PI * Index / Segments;
		Ring[Index] = ScreenPosition + FVector2D(FMath::Cos(Angle), FMath::Sin(Angle)) * RingRadius;
	}
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		for (int32 Index = 0; Index < Segments; ++Index)
		{
			const FVector2D& A = Ring[Index];
			const FVector2D& B = Ring[(Index + 1) % Segments];
			HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? Dark : Accent, Pass == 0 ? 6.0f : 2.5f);
		}
		HUD.DrawLine(ScreenPosition.X - Arm, ScreenPosition.Y - Arm, ScreenPosition.X + Arm, ScreenPosition.Y + Arm, Pass == 0 ? Dark : Accent, Pass == 0 ? 7.0f : 3.0f);
		HUD.DrawLine(ScreenPosition.X - Arm, ScreenPosition.Y + Arm, ScreenPosition.X + Arm, ScreenPosition.Y - Arm, Pass == 0 ? Dark : Accent, Pass == 0 ? 7.0f : 3.0f);
	}
}

void RTSSelectionHUD::DrawOrderNotice(AHUD& HUD, const FString& Label, const FLinearColor& Accent, float Alpha, int32 Width, int32 Height)
{
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Width <= 0 || Height <= 0 || Label.IsEmpty())
	{
		return;
	}
	const float Scale = FMath::Clamp(Height / 760.0f, 0.95f, 1.8f);
	float TextW = 0.0f, TextH = 0.0f;
	HUD.GetTextSize(Label, TextW, TextH, Font, Scale);
	const float PadX = 18.0f * Scale;
	const float PadY = 11.0f * Scale;
	const float PanelW = TextW + 2.0f * PadX;
	const float PanelH = TextH + 2.0f * PadY;
	const float X = (Width - PanelW) * 0.5f;
	const float Y = Height * 0.83f - PanelH * 0.5f;
	FLinearColor Bar = Accent;
	Bar.A = Alpha;
	HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, Ink.A * Alpha), X, Y, PanelW, PanelH);
	HUD.DrawRect(Bar, X, Y, PanelW, 2.5f * Scale);
	HUD.DrawRect(Bar, X, Y, 4.0f * Scale, PanelH);
	HUD.DrawText(Label, FLinearColor(1.0f, 1.0f, 1.0f, Alpha), X + PadX, Y + PadY, Font, Scale);
}

void RTSSelectionHUD::DrawTacticalBar(AHUD& HUD, const FString& FormationLabel, int32 BoundSlots, int32 Width, int32 Height)
{
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Width <= 0 || Height <= 0 || FormationLabel.IsEmpty())
	{
		return;
	}
	const float Scale = FMath::Clamp(Height / 1250.0f, 0.78f, 1.25f);
	FString Primary = FString::Printf(TEXT("队形  %s  ·  F 切换  ·  X 停止/解除保持  ·  H 保持原地  ·  Tab 轮换友队"), *FormationLabel);
	if (BoundSlots > 0)
	{
		Primary += FString::Printf(TEXT("  ·  编组 %d/9"), BoundSlots);
	}
	const FString Secondary = TEXT("右键 移动/点敌优先攻击  ·  A+左键 攻击移动（右键取消）  ·  Shift 追加  ·  C 掩体  ·  R 撤退");
	const FString Tertiary = TEXT("WASD 镜头  ·  Ctrl+1~9 编组  ·  1~9 召回");
	float PrimaryW = 0.0f, PrimaryH = 0.0f, SecondaryW = 0.0f, SecondaryH = 0.0f, TertiaryW = 0.0f, TertiaryH = 0.0f;
	HUD.GetTextSize(Primary, PrimaryW, PrimaryH, Font, Scale);
	HUD.GetTextSize(Secondary, SecondaryW, SecondaryH, Font, Scale);
	HUD.GetTextSize(Tertiary, TertiaryW, TertiaryH, Font, Scale);
	const float PadX = 15.0f * Scale;
	const float PadY = 9.0f * Scale;
	const float Gap = 3.0f * Scale;
	const float PanelW = FMath::Max(PrimaryW, FMath::Max(SecondaryW, TertiaryW)) + 2.0f * PadX;
	const float PanelH = PrimaryH + SecondaryH + TertiaryH + 2.0f * Gap + 2.0f * PadY;
	const float X = 16.0f * Scale;
	const float Y = Height - 14.0f * Scale - PanelH;
	HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.80f), X, Y, PanelW, PanelH);
	HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.90f), X, Y, 3.0f * Scale, PanelH);
	HUD.DrawText(Primary, FLinearColor(0.93f, 1.0f, 0.97f, 0.98f), X + PadX, Y + PadY, Font, Scale);
	HUD.DrawText(Secondary, FLinearColor(0.80f, 0.89f, 0.93f, 0.96f), X + PadX, Y + PadY + PrimaryH + Gap, Font, Scale);
	HUD.DrawText(Tertiary, FLinearColor(0.70f, 0.80f, 0.86f, 0.92f), X + PadX, Y + PadY + PrimaryH + SecondaryH + 2.0f * Gap, Font, Scale);
}

void RTSSelectionHUD::DrawOrderQueueHUD(AHUD& HUD, const APlayerController& Player, const TArray<FName>& SelectedGroups, int32 Width, int32 Height)
{
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	UWorld* World = Player.GetWorld();
	if (!Font || !World || Width <= 0 || Height <= 0)
	{
		return;
	}
	const URTSSquadMovementSubsystem* Movement = World->GetSubsystem<URTSSquadMovementSubsystem>();
	if (!Movement)
	{
		return;
	}
	const URTSCombatSimulation* Combat = World->GetSubsystem<URTSCombatSimulation>();
	const bool bCombatStarted = Combat && Combat->IsScenarioStarted();
	FRTSCombatSnapshot CombatSnapshot;
	if (bCombatStarted)
	{
		CombatSnapshot = Combat->GetSnapshot();
	}

	struct FQueueRow
	{
		FString Text;
		FLinearColor Color;
		FLinearColor Swatch;
	};
	TArray<FQueueRow> Rows;
	Rows.Add({TEXT("指令队列  ·  Shift追加  ·  H保持  ·  X解除"), FLinearColor(0.86f, 0.97f, 1.0f, 0.98f), Mint});

	struct FWorldOrder
	{
		int32 Number = 0;
		bool bActive = false;
		bool bHolding = false;
		FRTSSquadOrder Order;
		FVector Origin = FVector::ZeroVector;
		FLinearColor Color = FLinearColor::White;
	};
	TArray<FWorldOrder> WorldOrders;

	const auto ComputeOrigin = [&](FName Group, FVector& OutOrigin) -> bool
	{
		if (bCombatStarted)
		{
			FVector Sum = FVector::ZeroVector;
			int32 Count = 0;
			for (const FRTSCombatUnitSnapshot& Unit : CombatSnapshot.Units)
			{
				if (Unit.bAlive && Unit.GroupKey == Group)
				{
					Sum += Unit.Location;
					++Count;
				}
			}
			if (Count > 0)
			{
				OutOrigin = Sum / static_cast<double>(Count);
				return true;
			}
		}
		FVector Sum = FVector::ZeroVector;
		int32 Count = 0;
		for (const FRTSSquadMemberState& Member : Movement->GetMembers(Group))
		{
			if (const AActor* Actor = Member.Actor.Get())
			{
				Sum += Actor->GetActorLocation();
				++Count;
			}
		}
		if (Count > 0)
		{
			OutOrigin = Sum / static_cast<double>(Count);
			return true;
		}
		return false;
	};

	if (SelectedGroups.Num() == 0)
	{
		Rows.Add({TEXT("未选中队伍  ·  左键选队 / Tab 轮换友队"), FLinearColor(0.72f, 0.82f, 0.88f, 0.94f), FLinearColor(0.42f, 0.61f, 0.70f)});
	}

	for (FName Group : SelectedGroups)
	{
		const FLinearColor GroupColor = CombatGroupColor(Group, ERTSCombatFaction::Friendly);
		const FLinearColor BrightGroup = FMath::Lerp(GroupColor, FLinearColor::White, 0.42f);
		const FRTSSquadQueueSnapshot Snapshot = Movement->GetQueueSnapshot(Group);
		if (!Snapshot.bValid)
		{
			Rows.Add({FString::Printf(TEXT("%s  ·  无队列数据"), *SquadDisplayName(Group)), FLinearColor(0.72f, 0.82f, 0.88f, 0.94f), GroupColor});
			continue;
		}
		FString Header = SquadDisplayName(Group);
		if (Snapshot.bHolding)
		{
			Header += TEXT("  ·  保持原地");
		}
		else if (Snapshot.bHasActive)
		{
			Header += FString::Printf(TEXT("  ·  执行中 %.1fs"), Snapshot.ActiveElapsedSeconds);
		}
		else
		{
			Header += TEXT("  ·  空闲");
		}
		const FLinearColor HeaderColor = Snapshot.bHolding ? Mint : BrightGroup;
		Rows.Add({Header, HeaderColor, GroupColor});

		FVector Origin = FVector::ZeroVector;
		const bool bHasOrigin = ComputeOrigin(Group, Origin);
		for (int32 Index = 0; Index < Snapshot.Ordered.Num(); ++Index)
		{
			const FRTSSquadOrder& Order = Snapshot.Ordered[Index];
			const bool bActive = Snapshot.bHasActive && Index == 0;
			const bool bHolding = bActive && Snapshot.bHolding;
			const int32 Number = Index + 1;
			FString State;
			FLinearColor RowColor;
			if (bActive)
			{
				if (bHolding)
				{
					State = TEXT("保持");
					RowColor = Mint;
				}
				else
				{
					State = TEXT("执行");
					RowColor = FLinearColor(0.96f, 0.99f, 1.0f, 0.98f);
				}
			}
			else
			{
				State = TEXT("待执行");
				RowColor = FLinearColor(0.72f, 0.82f, 0.90f, 0.94f);
			}
			FString Desc;
			switch (Order.Type)
			{
			case ERTSSquadOrderType::Attack:
				Desc = Order.TargetUnitKey.IsNone() ? FString(TEXT("攻击（无目标）")) : FString::Printf(TEXT("攻击 → %s"), *ShortCombatKey(Order.TargetUnitKey));
				break;
			case ERTSSquadOrderType::AttackMove:
				Desc = TEXT("攻击移动 → 落点");
				break;
			case ERTSSquadOrderType::Move:
				Desc = TEXT("移动 → 落点");
				break;
			case ERTSSquadOrderType::HoldPosition:
				Desc = TEXT("保持原地");
				break;
			case ERTSSquadOrderType::Retreat:
				Desc = TEXT("撤退 → 集结点");
				break;
			case ERTSSquadOrderType::Stop:
				Desc = TEXT("停止");
				break;
			default:
				Desc = FString::Printf(TEXT("指令 #%d"), int32(Order.Type));
				break;
			}
			Rows.Add({FString::Printf(TEXT("#%d  %s  %s"), Number, *State, *Desc), RowColor,
				bActive ? BrightGroup : FLinearColor(0.52f, 0.64f, 0.72f, 0.86f)});
			if (bHasOrigin)
			{
				FWorldOrder Item;
				Item.Number = Number;
				Item.bActive = bActive;
				Item.bHolding = bHolding;
				Item.Order = Order;
				Item.Origin = Origin;
				Item.Color = BrightGroup;
				WorldOrders.Add(Item);
			}
		}
		if (Snapshot.Ordered.Num() == 0)
		{
			Rows.Add({TEXT("无活动/待执行指令"), FLinearColor(0.62f, 0.72f, 0.80f, 0.90f), FLinearColor(0.40f, 0.50f, 0.58f)});
		}
	}

	const float Scale = FMath::Clamp(Height / 1050.0f, 0.72f, 1.35f);
	const float TextScale = 0.72f * Scale;
	float MaxTextW = 0.0f, LineH = 0.0f;
	for (const FQueueRow& Row : Rows)
	{
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Row.Text, TextW, TextH, Font, TextScale);
		MaxTextW = FMath::Max(MaxTextW, TextW);
		LineH = FMath::Max(LineH, TextH);
	}
	const float PadX = 12.0f * Scale;
	const float PadY = 9.0f * Scale;
	const float RowGap = 3.0f * Scale;
	const float SwatchW = 8.0f * Scale;
	const float SwatchH = 9.0f * Scale;
	const float SwatchGap = 7.0f * Scale;
	const float PanelW = MaxTextW + SwatchW + SwatchGap + 2.0f * PadX;
	const float PanelH = 2.0f * PadY + LineH * Rows.Num() + RowGap * FMath::Max(0, Rows.Num() - 1);
	const float PanelX = Width - PanelW - 16.0f * Scale;
	const float PanelY = 16.0f * Scale;
	if (PanelX > 0.0f && PanelY + PanelH < Height)
	{
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.86f), PanelX, PanelY, PanelW, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.92f), PanelX, PanelY, 3.0f * Scale, PanelH);
		HUD.DrawRect(FLinearColor(Mint.R, Mint.G, Mint.B, 0.55f), PanelX, PanelY, PanelW, 1.5f * Scale);
		float CursorY = PanelY + PadY;
		for (const FQueueRow& Row : Rows)
		{
			HUD.DrawRect(Row.Swatch, PanelX + PadX, CursorY + (LineH - SwatchH) * 0.5f, SwatchW, SwatchH);
			HUD.DrawText(Row.Text, Row.Color, PanelX + PadX + SwatchW + SwatchGap, CursorY, Font, TextScale);
			CursorY += LineH + RowGap;
		}
	}

	// World-space numbered order lines: active solid, pending dashed, attack target lines warm red with diamond markers.
	for (const FWorldOrder& Item : WorldOrders)
	{
		FVector Target = FVector::ZeroVector;
		bool bHasTarget = false;
		bool bTargetLine = false;
		FLinearColor LineColor = Item.Color;
		FString Tag;
		switch (Item.Order.Type)
		{
		case ERTSSquadOrderType::Attack:
		{
			bTargetLine = true;
			LineColor = FLinearColor(1.0f, 0.42f, 0.30f);
			if (bCombatStarted)
			{
				for (const FRTSCombatUnitSnapshot& Unit : CombatSnapshot.Units)
				{
					if (Unit.UnitKey == Item.Order.TargetUnitKey && Unit.bAlive)
					{
						Target = Unit.Location;
						bHasTarget = true;
						break;
					}
				}
			}
			if (!bHasTarget && !Item.Order.Destination.IsNearlyZero())
			{
				Target = Item.Order.Destination;
				bHasTarget = true;
			}
			const FString TargetLabel = ShortCombatKey(Item.Order.TargetUnitKey);
			Tag = Item.bActive
				? FString::Printf(TEXT("#%d 攻击目标 %s"), Item.Number, *TargetLabel)
				: FString::Printf(TEXT("#%d 待执行·攻击 %s"), Item.Number, *TargetLabel);
			break;
		}
		case ERTSSquadOrderType::Move:
			Target = Item.Order.Destination;
			bHasTarget = true;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 移动落点"), Item.Number) : FString::Printf(TEXT("#%d 待执行·移动"), Item.Number);
			break;
		case ERTSSquadOrderType::AttackMove:
			Target = Item.Order.Destination;
			bHasTarget = true;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 攻击移动"), Item.Number) : FString::Printf(TEXT("#%d 待执行·攻击移动"), Item.Number);
			break;
		case ERTSSquadOrderType::Retreat:
			Target = Item.Order.Destination;
			bHasTarget = true;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 撤退集结点"), Item.Number) : FString::Printf(TEXT("#%d 待执行·撤退"), Item.Number);
			break;
		case ERTSSquadOrderType::HoldPosition:
			Target = Item.Origin;
			bHasTarget = true;
			LineColor = Mint;
			Tag = Item.bActive ? FString::Printf(TEXT("#%d 保持原地"), Item.Number) : FString::Printf(TEXT("#%d 待执行·保持"), Item.Number);
			break;
		default:
			break;
		}
		if (!bHasTarget)
		{
			continue;
		}
		FVector2D OriginScreen, TargetScreen;
		if (!Player.ProjectWorldLocationToScreen(Item.Origin + FVector(0.0, 0.0, 180.0), OriginScreen)
			|| !Player.ProjectWorldLocationToScreen(Target + FVector(0.0, 0.0, bTargetLine ? 210.0 : 8.0), TargetScreen))
		{
			continue;
		}
		if (TargetScreen.X < 8.0 || TargetScreen.Y < 8.0 || TargetScreen.X > Width - 8.0 || TargetScreen.Y > Height - 8.0)
		{
			continue;
		}
		const float Alpha = Item.bActive ? 1.0f : 0.55f;
		const FLinearColor DrawColor(LineColor.R, LineColor.G, LineColor.B, Alpha);
		const FLinearColor DarkLine(Ink.R, Ink.G, Ink.B, (Item.bActive ? 0.65f : 0.35f) * Alpha);
		const float Thick = (Item.bActive ? 2.6f : 1.6f) * Scale;
		if (Item.Order.Type != ERTSSquadOrderType::HoldPosition)
		{
			if (Item.bActive)
			{
				HUD.DrawLine(OriginScreen.X, OriginScreen.Y, TargetScreen.X, TargetScreen.Y, DarkLine, Thick + 3.0f * Scale);
				HUD.DrawLine(OriginScreen.X, OriginScreen.Y, TargetScreen.X, TargetScreen.Y, DrawColor, Thick);
			}
			else
			{
				const FVector2D Delta = TargetScreen - OriginScreen;
				const double Length = Delta.Size();
				if (Length > 4.0)
				{
					const int32 Dashes = FMath::Clamp(FMath::CeilToInt(Length / (24.0 * Scale)), 2, 48);
					for (int32 Dash = 0; Dash < Dashes; Dash += 2)
					{
						const double T0 = static_cast<double>(Dash) / Dashes;
						const double T1 = FMath::Min(1.0, static_cast<double>(Dash + 1) / Dashes + 0.025);
						const FVector2D A0 = OriginScreen + Delta * T0;
						const FVector2D A1 = OriginScreen + Delta * T1;
						HUD.DrawLine(A0.X, A0.Y, A1.X, A1.Y, DarkLine, Thick + 2.0f * Scale);
						HUD.DrawLine(A0.X, A0.Y, A1.X, A1.Y, DrawColor, Thick);
					}
				}
			}
		}
		if (Item.Order.Type == ERTSSquadOrderType::HoldPosition)
		{
			const float Radius = (Item.bActive ? 13.0f : 9.0f) * Scale;
			DrawCombatRing(HUD, TargetScreen, Radius, DarkLine, 4.0f * Scale, 16);
			DrawCombatRing(HUD, TargetScreen, Radius, DrawColor, (Item.bActive ? 2.2f : 1.4f) * Scale, 16);
		}
		else if (bTargetLine)
		{
			const float Radius = (Item.bActive ? 12.0f : 9.0f) * Scale;
			const FVector2D Tips[4] = {TargetScreen + FVector2D(0.0, -Radius), TargetScreen + FVector2D(Radius, 0.0), TargetScreen + FVector2D(0.0, Radius), TargetScreen + FVector2D(-Radius, 0.0)};
			for (int32 Pass = 0; Pass < 2; ++Pass)
			{
				for (int32 Index = 0; Index < 4; ++Index)
				{
					const FVector2D& A = Tips[Index];
					const FVector2D& B = Tips[(Index + 1) % 4];
					HUD.DrawLine(A.X, A.Y, B.X, B.Y, Pass == 0 ? DarkLine : DrawColor, Pass == 0 ? Thick + 3.0f * Scale : Thick);
				}
			}
		}
		else
		{
			const float Radius = (Item.bActive ? 9.0f : 6.5f) * Scale;
			DrawCombatRing(HUD, TargetScreen, Radius, DarkLine, (Item.bActive ? 4.0f : 3.0f) * Scale, 12);
			DrawCombatRing(HUD, TargetScreen, Radius, DrawColor, (Item.bActive ? 1.8f : 1.2f) * Scale, 12);
		}
		const float TagScale = (Item.bActive ? 0.62f : 0.56f) * Scale;
		DrawWorldTag(HUD, Font, Tag, FVector2D(TargetScreen.X, TargetScreen.Y + 14.0f * Scale), DrawColor, TagScale, true);
	}
}

void RTSSelectionHUD::DrawCombatHUD(AHUD& HUD, const APlayerController& Player, const FRTSCombatSnapshot& Snapshot, const TArray<FRTSCombatEvent>& Events, const TArray<FName>& SelectedGroups, const FRTSCombatTuning& Tuning, int32 Width, int32 Height)
{
	UFont* Font = GEngine ? GEngine->GetLargeFont() : nullptr;
	if (!Font || Width <= 0 || Height <= 0)
	{
		return;
	}
	const float Scale = FMath::Clamp(Height / 1050.0f, 0.72f, 1.35f);
	const float Now = Snapshot.ElapsedSeconds;

	// 1) Brief world-space pulses and hit hints. Freeze/fade them out while paused so old events do not linger.
	if (!Snapshot.bPaused)
	{
		for (const FRTSCombatEvent& Event : Events)
		{
			const float Age = static_cast<float>(Now - Event.TimeSeconds);
			if (Age < 0.0f)
			{
				continue;
			}
			if (Event.Type == ERTSCombatEventType::FirePulse && Age <= 0.26f)
			{
				const FRTSCombatUnitSnapshot* Source = FindCombatUnit(Snapshot, Event.SourceKey);
				const FRTSCombatUnitSnapshot* Target = FindCombatUnit(Snapshot, Event.TargetKey);
				if (!Source || !Target)
				{
					continue;
				}
				FVector2D From, To;
				if (!Player.ProjectWorldLocationToScreen(Source->Location + FVector(0.0, 0.0, 220.0), From)
					|| !Player.ProjectWorldLocationToScreen(Target->Location + FVector(0.0, 0.0, 220.0), To))
				{
					continue;
				}
				const float Fade = FMath::Clamp(1.0f - Age / 0.26f, 0.0f, 1.0f);
				const FLinearColor Base = CombatGroupColor(Source->GroupKey, Source->Faction);
				HUD.DrawLine(From.X, From.Y, To.X, To.Y, FLinearColor(Ink.R, Ink.G, Ink.B, 0.55f * Fade), 6.0f * Scale);
				HUD.DrawLine(From.X, From.Y, To.X, To.Y, FLinearColor(Base.R, Base.G, Base.B, 0.95f * Fade), 2.5f * Scale);
				DrawCombatRing(HUD, To, 24.0f + 46.0f * (Age / 0.26f), FLinearColor(Base.R, Base.G, Base.B, 0.65f * Fade), 2.0f * Scale, 16);
			}
			else if (Event.Type == ERTSCombatEventType::DamageApplied && Age <= 0.46f)
			{
				const FRTSCombatUnitSnapshot* Target = FindCombatUnit(Snapshot, Event.TargetKey);
				if (!Target)
				{
					continue;
				}
				FVector2D HitPoint;
				if (!Player.ProjectWorldLocationToScreen(Target->Location + FVector(0.0, 0.0, 290.0), HitPoint))
				{
					continue;
				}
				const float Fade = FMath::Clamp(1.0f - Age / 0.46f, 0.0f, 1.0f);
				const FLinearColor HitColor(1.0f, 0.86f, 0.32f, Fade);
				DrawCombatRing(HUD, HitPoint, 18.0f + 62.0f * (Age / 0.46f), HitColor, 2.5f * Scale, 18);
				const FString Label = FString::Printf(TEXT("受击 -%.0f"), Event.Value);
				const float LabelScale = 0.62f * Scale;
				float LabelW = 0.0f, LabelH = 0.0f;
				HUD.GetTextSize(Label, LabelW, LabelH, Font, LabelScale);
				const float LabelX = HitPoint.X - LabelW * 0.5f;
				const float LabelY = HitPoint.Y - LabelH - 8.0f * Scale - Age * 54.0f;
				HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.72f * Fade), LabelX - 5.0f * Scale, LabelY - 2.0f, LabelW + 10.0f * Scale, LabelH + 4.0f);
				HUD.DrawText(Label, FLinearColor(HitColor.R, HitColor.G, HitColor.B, Fade), LabelX, LabelY, Font, LabelScale);
			}
			else if (Event.Type == ERTSCombatEventType::UnitDestroyed && Age <= 0.55f)
			{
				const FRTSCombatUnitSnapshot* Unit = FindCombatUnit(Snapshot, Event.SourceKey);
				if (!Unit)
				{
					continue;
				}
				FVector2D Center;
				if (!Player.ProjectWorldLocationToScreen(Unit->Location + FVector(0.0, 0.0, 200.0), Center))
				{
					continue;
				}
				const float Fade = FMath::Clamp(1.0f - Age / 0.55f, 0.0f, 1.0f);
				DrawCombatRing(HUD, Center, 20.0f + 86.0f * (Age / 0.55f), FLinearColor(1.0f, 0.42f, 0.26f, Fade), 3.0f * Scale, 22);
				DrawCombatRing(HUD, Center, 10.0f + 44.0f * (Age / 0.55f), FLinearColor(1.0f, 0.78f, 0.30f, 0.8f * Fade), 2.0f * Scale, 16);
			}
		}
	}

	// 2) Small per-unit health and energy bars above each living combatant.
	const float BarWidth = 44.0f * Scale;
	const float HealthHeight = 5.0f * Scale;
	const float EnergyHeight = 3.0f * Scale;
	const float BarGap = 2.0f * Scale;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		if (!Unit.bAlive)
		{
			continue;
		}
		FVector2D Screen;
		if (!Player.ProjectWorldLocationToScreen(Unit.Location + FVector(0.0, 0.0, 408.0), Screen))
		{
			continue;
		}
		if (Screen.X < 0.0f || Screen.Y < 0.0f || Screen.X > Width || Screen.Y > Height)
		{
			continue;
		}
		const FLinearColor UnitColor = CombatGroupColor(Unit.GroupKey, Unit.Faction);
		const float BarX = Screen.X - BarWidth * 0.5f;
		const float BarY = Screen.Y;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.84f), BarX - 2.0f, BarY - 2.0f, BarWidth + 4.0f, HealthHeight + EnergyHeight + BarGap + 4.0f);
		const float HealthPct = Unit.MaxHealth > 0.0f ? FMath::Clamp(Unit.Health / Unit.MaxHealth, 0.0f, 1.0f) : 0.0f;
		HUD.DrawRect(FLinearColor(UnitColor.R, UnitColor.G, UnitColor.B, 0.98f), BarX, BarY, BarWidth * HealthPct, HealthHeight);
		const float EnergyPct = Unit.MaxEnergy > 0.0f ? FMath::Clamp(Unit.Energy / Unit.MaxEnergy, 0.0f, 1.0f) : 0.0f;
		const FLinearColor EnergyColor = Unit.bRecharging ? FLinearColor(1.0f, 0.72f, 0.20f, 0.98f) : FLinearColor(0.78f, 0.94f, 1.0f, 0.90f);
		HUD.DrawRect(EnergyColor, BarX, BarY + HealthHeight + BarGap, BarWidth * EnergyPct, EnergyHeight);
	}

	// 3) Faction counts, group status and a short event feed in a compact top-right panel.
	DrawCombatCoverPoints(HUD, Player, Snapshot, SelectedGroups, Width, Height, Scale);
	int32 G1Alive = 0, G1Total = 0, G2Alive = 0, G2Total = 0, G3Alive = 0, G3Total = 0;
	for (const FRTSCombatUnitSnapshot& Unit : Snapshot.Units)
	{
		const FString Key = Unit.GroupKey.ToString();
		if (Key.EndsWith(TEXT("G1")))
		{
			++G1Total;
			if (Unit.bAlive) { ++G1Alive; }
		}
		else if (Key.EndsWith(TEXT("G2")))
		{
			++G2Total;
			if (Unit.bAlive) { ++G2Alive; }
		}
		else if (Key.EndsWith(TEXT("G3")))
		{
			++G3Total;
			if (Unit.bAlive) { ++G3Alive; }
		}
		else if (Unit.Faction == ERTSCombatFaction::Enemy)
		{
			++G2Total;
			if (Unit.bAlive) { ++G2Alive; }
		}
		else
		{
			++G3Total;
			if (Unit.bAlive) { ++G3Alive; }
		}
	}

	FString StateText = TEXT("交战中");
	FLinearColor StateColor = Mint;
	switch (Snapshot.Outcome)
	{
	case ERTSCombatOutcome::FriendlyVictory: StateText = TEXT("友方胜利"); StateColor = FLinearColor(0.34f, 1.0f, 0.62f); break;
	case ERTSCombatOutcome::EnemyVictory: StateText = TEXT("敌方胜利"); StateColor = FLinearColor(1.0f, 0.30f, 0.22f); break;
	case ERTSCombatOutcome::Draw: StateText = TEXT("平局"); StateColor = CombatAmber; break;
	default:
		if (Snapshot.bPaused) { StateText = TEXT("已暂停"); StateColor = CombatAmber; }
		else if (Snapshot.bBufferActive) { StateText = TEXT("备战缓冲"); StateColor = FLinearColor(0.45f, 0.85f, 1.0f); }
		break;
	}

	struct FPanelLine
	{
		FString Text;
		FLinearColor Color;
		FLinearColor Swatch;
		bool bHasSwatch = false;
	};
	TArray<FPanelLine> Lines;
	const auto AddLine = [&Lines](const FString& Text, const FLinearColor& Color, const FLinearColor& Swatch, bool bHasSwatch)
	{
		FPanelLine Line;
		Line.Text = Text;
		Line.Color = Color;
		Line.Swatch = Swatch;
		Line.bHasSwatch = bHasSwatch;
		Lines.Add(MoveTemp(Line));
	};

	AddLine(FString::Printf(TEXT("战斗  ·  %s  ·  %.1fs"), *StateText, Snapshot.ElapsedSeconds), StateColor, StateColor, false);
	if (Snapshot.bBufferActive && Snapshot.Outcome == ERTSCombatOutcome::Ongoing)
	{
		AddLine(FString::Printf(TEXT("缓冲倒计时  %.1f 秒"), Snapshot.BufferRemaining), FLinearColor(1.0f, 0.80f, 0.34f), CombatAmber, false);
	}
	AddLine(FString::Printf(TEXT("友方 %d/%d    敌方 %d/%d"), Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Snapshot.EnemyAlive, Snapshot.EnemyTotal), FLinearColor(0.94f, 0.97f, 1.0f, 0.98f), FLinearColor::White, false);
	AddLine(FString::Printf(TEXT("G1 蓝队  %d/%d"), G1Alive, G1Total), FLinearColor(0.56f, 0.78f, 1.0f, 0.98f), CombatBlue, true);
	AddLine(FString::Printf(TEXT("G3 青队  %d/%d"), G3Alive, G3Total), FLinearColor(0.54f, 0.94f, 1.0f, 0.98f), CombatCyan, true);
	AddLine(FString::Printf(TEXT("G2 红队  %d/%d  ·  敌方"), G2Alive, G2Total), FLinearColor(1.0f, 0.62f, 0.56f, 0.98f), CombatRed, true);
	AddLine(FString::Printf(TEXT("交火 %d 对  ·  射击 %d  ·  伤害 %.0f"), Snapshot.ActiveEngagements, Snapshot.TotalShotsFired, Snapshot.TotalDamageApplied), FLinearColor(0.86f, 0.92f, 0.96f, 0.96f), FLinearColor::White, false);
	AddLine(FString::Printf(TEXT("最低能量 %.0f%%  ·  掩体阻断 %d 对"), Snapshot.MinEnergyObserved, Snapshot.OccludedEnemyPairs), FLinearColor(0.80f, 0.88f, 0.94f, 0.94f), FLinearColor::White, false);

	const int32 FeedStart = Lines.Num();
	int32 FeedCount = 0;
	for (int32 Index = Events.Num() - 1; Index >= 0 && FeedCount < 3; --Index)
	{
		const FRTSCombatEvent& Event = Events[Index];
		const float Age = static_cast<float>(Now - Event.TimeSeconds);
		if (Age < 0.0f || Age > 2.6f)
		{
			continue;
		}
		FString Text;
		FLinearColor Color(0.90f, 0.94f, 0.98f, 1.0f);
		switch (Event.Type)
		{
		case ERTSCombatEventType::DamageApplied:
			Text = FString::Printf(TEXT("受击  %s  -%.0f"), *ShortCombatKey(Event.TargetKey), Event.Value);
			Color = FLinearColor(1.0f, 0.86f, 0.36f, 1.0f);
			break;
		case ERTSCombatEventType::UnitDestroyed:
			Text = FString::Printf(TEXT("击毁  %s"), *ShortCombatKey(Event.SourceKey));
			Color = FLinearColor(1.0f, 0.48f, 0.36f, 1.0f);
			break;
		case ERTSCombatEventType::EnergyDepleted:
			Text = FString::Printf(TEXT("能量低  %s 回充"), *ShortCombatKey(Event.SourceKey));
			Color = FLinearColor(0.76f, 0.85f, 0.95f, 1.0f);
			break;
		case ERTSCombatEventType::EnergyRecovered:
			Text = FString::Printf(TEXT("能量恢复  %s"), *ShortCombatKey(Event.SourceKey));
			Color = FLinearColor(0.62f, 1.0f, 0.86f, 1.0f);
			break;
		default:
			continue;
		}
		Color.A = FMath::Clamp(1.0f - (Age - 1.7f) / 0.9f, 0.25f, 1.0f);
		AddLine(Text, Color, Color, false);
		++FeedCount;
	}
	if (FeedCount == 0)
	{
		Lines.SetNum(FeedStart);
	}

	const float TextScale = 0.80f * Scale;
	float MaxTextW = 0.0f;
	float LineH = 0.0f;
	for (const FPanelLine& Line : Lines)
	{
		float TextW = 0.0f, TextH = 0.0f;
		HUD.GetTextSize(Line.Text, TextW, TextH, Font, TextScale);
		MaxTextW = FMath::Max(MaxTextW, TextW);
		LineH = FMath::Max(LineH, TextH);
	}
	const float PadX = 13.0f * Scale;
	const float PadY = 10.0f * Scale;
	const float RowGap = 4.0f * Scale;
	const float SwatchW = 10.0f * Scale;
	const float SwatchH = 10.0f * Scale;
	const float SwatchGap = 7.0f * Scale;
	const float PanelW = MaxTextW + SwatchW + SwatchGap + 2.0f * PadX;
	const float ExtraGap = FeedCount > 0 ? 8.0f * Scale : 0.0f;
	const float PanelH = 2.0f * PadY + LineH * Lines.Num() + RowGap * FMath::Max(0, Lines.Num() - 1) + ExtraGap;
	const float PanelX = Width - PanelW - 16.0f * Scale;
	const float PanelY = Height - PanelH - 16.0f * Scale;
	HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.88f), PanelX, PanelY, PanelW, PanelH);
	HUD.DrawRect(FLinearColor(StateColor.R, StateColor.G, StateColor.B, 0.95f), PanelX, PanelY, 4.0f * Scale, PanelH);
	HUD.DrawRect(FLinearColor(StateColor.R, StateColor.G, StateColor.B, 0.85f), PanelX, PanelY, PanelW, 2.5f * Scale);
	float CursorY = PanelY + PadY;
	for (int32 Index = 0; Index < Lines.Num(); ++Index)
	{
		if (FeedCount > 0 && Index == FeedStart)
		{
			HUD.DrawLine(PanelX + PadX, CursorY - RowGap * 0.5f, PanelX + PanelW - PadX, CursorY - RowGap * 0.5f, FLinearColor(0.32f, 0.44f, 0.52f, 0.65f), 1.0f);
			CursorY += ExtraGap;
		}
		const FPanelLine& Line = Lines[Index];
		float TextX = PanelX + PadX;
		if (Line.bHasSwatch)
		{
			HUD.DrawRect(Line.Swatch, TextX, CursorY + (LineH - SwatchH) * 0.5f, SwatchW, SwatchH);
			TextX += SwatchW + SwatchGap;
		}
		HUD.DrawText(Line.Text, Line.Color, TextX, CursorY, Font, TextScale);
		CursorY += LineH + RowGap;
	}

	// 3b) Selected-squad tactical status (suppression, morale, cover reservation/protection, retreat recovery, C/R hints).
	DrawCombatCommandPanel(HUD, Font, Snapshot, SelectedGroups, Tuning, Scale, Width, Height);

	// 4) End-state banner, only after the simulation resolves.
	if (Snapshot.Outcome != ERTSCombatOutcome::Ongoing)
	{
		FString Title = TEXT("平局");
		FLinearColor Accent = CombatAmber;
		if (Snapshot.Outcome == ERTSCombatOutcome::FriendlyVictory)
		{
			Title = TEXT("友方胜利");
			Accent = FLinearColor(0.34f, 1.0f, 0.62f);
		}
		else if (Snapshot.Outcome == ERTSCombatOutcome::EnemyVictory)
		{
			Title = TEXT("敌方胜利");
			Accent = FLinearColor(1.0f, 0.30f, 0.22f);
		}
		const FString Subtitle = FString::Printf(TEXT("战斗结束  ·  友方 %d/%d  ·  敌方 %d/%d  ·  %.1fs"),
			Snapshot.FriendlyAlive, Snapshot.FriendlyTotal, Snapshot.EnemyAlive, Snapshot.EnemyTotal, Snapshot.ElapsedSeconds);
		const float TitleScale = FMath::Clamp(Height / 720.0f, 1.0f, 2.0f);
		const float SubScale = 0.52f * TitleScale;
		float TitleW = 0.0f, TitleH = 0.0f, SubW = 0.0f, SubH = 0.0f;
		HUD.GetTextSize(Title, TitleW, TitleH, Font, TitleScale);
		HUD.GetTextSize(Subtitle, SubW, SubH, Font, SubScale);
		const float BannerW = FMath::Max(TitleW, SubW) + 64.0f * Scale;
		const float BannerH = TitleH + SubH + 36.0f * Scale;
		const float BannerX = (Width - BannerW) * 0.5f;
		const float BannerY = Height * 0.27f;
		HUD.DrawRect(FLinearColor(Ink.R, Ink.G, Ink.B, 0.93f), BannerX, BannerY, BannerW, BannerH);
		HUD.DrawRect(Accent, BannerX, BannerY, BannerW, 3.0f * Scale);
		HUD.DrawRect(Accent, BannerX, BannerY + BannerH - 3.0f * Scale, BannerW, 3.0f * Scale);
		HUD.DrawText(Title, FLinearColor::White, BannerX + (BannerW - TitleW) * 0.5f, BannerY + 16.0f * Scale, Font, TitleScale);
		HUD.DrawText(Subtitle, FLinearColor(0.86f, 0.92f, 0.97f, 0.96f), BannerX + (BannerW - SubW) * 0.5f, BannerY + 16.0f * Scale + TitleH + 4.0f * Scale, Font, SubScale);
	}
}

