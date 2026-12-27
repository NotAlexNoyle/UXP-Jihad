/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "JihadDark.h"

#include <math.h>
#include "mozilla/Preferences.h"
#include "mozilla/RefPtr.h"
#include "mozilla/gfx/2D.h"
#include "imgIContainer.h"
#include "nsContentUtils.h"
#include "nsCSSFrameConstructor.h"
#include "nsDisplayList.h"
#include "nsIDocument.h"
#include "nsIPresShell.h"
#include "nsIScrollableFrame.h"
#include "nsIURI.h"
#include "nsNetUtil.h"
#include "nsPresContext.h"
#include "nsStyleStructInlines.h"
#include "nsSVGOuterSVGFrame.h"
#include "nsSVGUtils.h"

namespace mozilla {

// The darkest a light ground gets (white: #1c1c1c), the lightest any ground may
// be, and the darkest words may be: (kWordsMin + .05) / (kGroundMax + .05) is
// 4.5.
static const float kGroundOfWhite = 0.0116f;
static const float kGroundMax = 0.045f;
static const float kWordsMin = 0.3775f;
static const float kWordsOfBlack = 0.80f;

static float sLinear[256];
static uint8_t sCoded[1025];   // back, by 1024ths of the square root
static bool sTables = false;

static void
MakeTables()
{
  for (int i = 0; i < 256; i++) {
    const float v = i / 255.0f;
    sLinear[i] = v <= 0.03928f ? v / 12.92f : powf((v + 0.055f) / 1.055f, 2.4f);
  }
  for (int i = 0; i <= 1024; i++) {
    const float l = (i / 1024.0f) * (i / 1024.0f);
    const float v = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1 / 2.4f) - 0.055f;
    sCoded[i] = uint8_t(v * 255.0f + 0.5f);
  }
  sTables = true;
}

struct Linear
{
  float r, g, b;
  explicit Linear(nscolor c)
  {
    if (!sTables) {
      MakeTables();
    }
    r = sLinear[NS_GET_R(c)];
    g = sLinear[NS_GET_G(c)];
    b = sLinear[NS_GET_B(c)];
  }
  float Luminance() const { return 0.2126f * r + 0.7152f * g + 0.0722f * b; }
  static uint8_t Code(float aLinear)
  {
    const float s = sqrtf(aLinear <= 0 ? 0 : aLinear >= 1 ? 1 : aLinear);
    return sCoded[int(s * 1024.0f + 0.5f)];
  }
  // The same hue at another luminance: darker by less of the light, lighter by
  // white mixed in.
  nscolor At(float aTo, nscolor aAlphaOf) const
  {
    const float l = Luminance();
    float R = r, G = g, B = b;
    if (aTo < l) {
      const float k = aTo / l;
      R *= k; G *= k; B *= k;
    } else if (aTo > l) {
      const float t = (aTo - l) / (1 - l);
      R += (1 - R) * t; G += (1 - G) * t; B += (1 - B) * t;
    }
    return NS_RGBA(Code(R), Code(G), Code(B), NS_GET_A(aAlphaOf));
  }
};

float
JihadDark::Luminance(nscolor aColor)
{
  return Linear(aColor).Luminance();
}

nscolor
JihadDark::Ground(nscolor aColor)
{
  if (NS_GET_A(aColor) == 0) {
    return aColor;
  }
  const Linear c(aColor);
  const float l = c.Luminance();
  if (l <= kGroundMax) {
    return aColor;
  }
  // The lighter it was the darker it gets: a card a little darker than the
  // white page it lies on stands a little out of the dark one.
  return c.At(kGroundMax - (l - kGroundMax) / (1 - kGroundMax) * (kGroundMax - kGroundOfWhite), aColor);
}

nscolor
JihadDark::Words(nscolor aColor)
{
  if (NS_GET_A(aColor) == 0) {
    return aColor;
  }
  const Linear c(aColor);
  const float l = c.Luminance();
  if (l >= kWordsMin) {
    return aColor;
  }
  return c.At(kWordsOfBlack - l / kWordsMin * (kWordsOfBlack - kWordsMin), aColor);
}

nscolor
JihadDark::Line(nscolor aColor)
{
  if (NS_GET_A(aColor) == 0) {
    return aColor;
  }
  const Linear c(aColor);
  return c.At(0.05f + (1 - c.Luminance()) * 0.2f, aColor);
}

nscolor
JihadDark::Edge(nscolor aColor)
{
  if (NS_GET_A(aColor) == 0) {
    return aColor;
  }
  return Linear(aColor).At(0.2f, aColor);
}

nscolor
JihadDark::FieldLine(nscolor aColor)
{
  const nscolor line = Line(aColor);
  return NS_GET_A(line) == 0 || Luminance(line) >= 0.135f
         ? line : Linear(line).At(0.135f, line);
}

/* static */ bool
JihadDark::On()
{
  static bool sWanted = false;
  static bool sCached = false;
  if (!sCached) {
    sCached = true;
    Preferences::AddBoolVarCache(&sWanted, "browser.display.dark_pages", false);
  }
  return sWanted;
}

// Whether a site of a preference's " site site " is the host, or a domain over
// it, or "=" and the host.
static bool
Names(const char* aPreference, const nsACString& aHost)
{
  const nsAdoptingCString sites = Preferences::GetCString(aPreference);
  if (sites.IsEmpty()) {
    return false;
  }
  if (sites.Find(NS_LITERAL_CSTRING(" =") + aHost + NS_LITERAL_CSTRING(" ")) != kNotFound) {
    return true;
  }
  nsAutoCString part(NS_LITERAL_CSTRING(" ") + aHost + NS_LITERAL_CSTRING(" "));
  while (sites.Find(part) == kNotFound) {
    const int32_t dot = part.FindChar('.');
    if (dot == kNotFound) {
      return false;
    }
    part.Cut(1, dot);
  }
  return true;
}

// A frame's page goes with the page it stands on.
static nsIDocument*
PageOf(nsIDocument* aDocument)
{
  nsIDocument* top = aDocument;
  for (nsIDocument* up = top->GetParentDocument();
       up && !nsContentUtils::IsSystemPrincipal(up->NodePrincipal());
       up = up->GetParentDocument()) {
    top = up;
  }
  return top;
}

// The sites left light, and those that only the private pages leave light.
/* static */ bool
JihadDark::LeftLight(nsIDocument* aDocument)
{
  nsIDocument* top = PageOf(aDocument);
  nsIURI* uri = top->GetDocumentURI();
  nsAutoCString host;
  if (!uri || NS_FAILED(uri->GetAsciiHost(host)) || host.IsEmpty()) {
    return false;
  }
  const bool left = Names("browser.display.dark_pages.not", host);
  if (!nsContentUtils::IsInPrivateBrowsing(top)) {
    return left;
  }
  return left ? !Names("browser.display.dark_pages.not.private_dark", host)
              : Names("browser.display.dark_pages.not.private", host);
}

/* static */ bool
JihadDark::Wanted(nsIDocument* aDocument)
{
  if (!On() || !aDocument || aDocument->IsBeingUsedAsImage() ||
      nsContentUtils::IsSystemPrincipal(aDocument->NodePrincipal())) {
    return false;
  }
  nsIURI* uri = PageOf(aDocument)->GetDocumentURI();
  if (!uri) {
    return false;
  }
  bool own = false;
  if (NS_FAILED(uri->SchemeIs("about", &own)) || (own && !NS_IsAboutBlank(uri)) ||
      (NS_SUCCEEDED(uri->SchemeIs("chrome", &own)) && own) ||
      (NS_SUCCEEDED(uri->SchemeIs("resource", &own)) && own)) {
    return false;
  }
  return !LeftLight(aDocument);
}

bool JihadDark::sAsWritten = false;
bool JihadDark::sAsWords = false;

/* static */ bool
JihadDark::Draws(const nsPresContext* aPresContext)
{
  return aPresContext->DrawsDark() && !sAsWritten;
}

// ---- what words lie on ----

struct Cover
{
  nsRect mRect;
  bool mPicture;
};
typedef AutoTArray<Cover, 32> CoverList;

static bool
LiesOnPicture(const CoverList& aCovers, const nsPoint& aPoint, bool aElse)
{
  for (uint32_t i = aCovers.Length(); i > 0; i--) {
    if (aCovers[i - 1].mRect.Contains(aPoint)) {
      return aCovers[i - 1].mPicture;
    }
  }
  return aElse;
}

static void
NoteList(nsDisplayListBuilder* aBuilder, nsDisplayList* aList, CoverList& aCovers,
         bool aElse)
{
  for (nsDisplayItem* item = aList->GetBottom(); item; item = item->GetAbove()) {
    bool snap;
    switch (item->GetType()) {
      case nsDisplayItem::TYPE_TEXT:
        item->SetLiesOnPicture(LiesOnPicture(aCovers,
          item->GetClippedBounds(aBuilder).Center(), aElse));
        continue;
      case nsDisplayItem::TYPE_VIDEO:
        aCovers.AppendElement(Cover{ item->GetClippedBounds(aBuilder), true });
        continue;
      case nsDisplayItem::TYPE_IMAGE:
      case nsDisplayItem::TYPE_CANVAS:
      case nsDisplayItem::TYPE_PLUGIN:
      case nsDisplayItem::TYPE_BACKGROUND:
      case nsDisplayItem::TYPE_CANVAS_BACKGROUND_IMAGE: {
        const nsRect opaque = item->GetOpaqueRegion(aBuilder, &snap).GetBounds();
        if (!opaque.IsEmpty()) {
          aCovers.AppendElement(Cover{
            opaque.Intersect(item->GetClippedBounds(aBuilder)),
            !item->IsGradient() });
        } else if (nsCOMPtr<imgIContainer> picture = item->PictureDrawn()) {
          if (picture->JihadCovers()) {
            aCovers.AppendElement(Cover{ item->GetClippedBounds(aBuilder), true });
          }
        }
        continue;
      }
      case nsDisplayItem::TYPE_SOLID_COLOR:
        if (item->Frame()->GetType() == nsGkAtoms::svgOuterSVGFrame) {
          // a drawing's light plate
          aCovers.AppendElement(Cover{ item->GetClippedBounds(aBuilder), true });
        }
        continue;
      case nsDisplayItem::TYPE_BACKGROUND_COLOR:
      case nsDisplayItem::TYPE_CANVAS_BACKGROUND_COLOR:
      case nsDisplayItem::TYPE_TABLE_CELL_BACKGROUND:
      case nsDisplayItem::TYPE_BUTTON_BORDER_BACKGROUND:
      case nsDisplayItem::TYPE_FIELDSET_BORDER_BACKGROUND:
        // More than half of what is seen there is this colour.
        if (NS_GET_A(item->Frame()->StyleBackground()->mBackgroundColor) >= 128 &&
            item->Frame()->StyleBackground()->BottomLayer().mClip != StyleGeometryBox::Text) {
          aCovers.AppendElement(Cover{ item->GetClippedBounds(aBuilder), false });
        }
        continue;
      case nsDisplayItem::TYPE_TRANSFORM: {
        nsDisplayList* children = item->GetChildren();
        if (!children) {
          continue;
        }
        // Another place to measure from.
        CoverList covers;
        NoteList(aBuilder, children, covers,
                 LiesOnPicture(aCovers, item->GetClippedBounds(aBuilder).Center(), aElse));
        const uint32_t few = std::min<uint32_t>(covers.Length(), 8);
        for (uint32_t i = 0; i < few; i++) {
          const nsRect at =
            nsDisplayTransform::TransformRect(covers[i].mRect, item->Frame()) +
            item->ToReferenceFrame();
          aCovers.AppendElement(Cover{
            at.Intersect(item->GetClippedBounds(aBuilder)), covers[i].mPicture });
        }
        continue;
      }
      default:
        break;
    }
    if (nsDisplayList* children = item->GetSameCoordinateSystemChildren()) {
      const uint32_t before = aCovers.Length();
      NoteList(aBuilder, children, aCovers, aElse);
      if (item->GetType() == nsDisplayItem::TYPE_OPACITY &&
          item->Frame()->StyleEffects()->mOpacity < 0.5f) {
        aCovers.TruncateLength(before);
      }
    }
  }
}

/* static */ void
JihadDark::NoteWhatWordsLieOn(nsDisplayListBuilder* aBuilder, nsDisplayList* aList)
{
  CoverList covers;
  NoteList(aBuilder, aList, covers, false);
}

// ---- the box that covers the page ----

// Of the first words under a frame, how many are light and how many are not.
static void
CountWords(nsIFrame* aFrame, uint32_t& aLeft, uint32_t& aLight, uint32_t& aAll)
{
  for (nsIFrame* kid : aFrame->PrincipalChildList()) {
    if (aLeft == 0) {
      return;
    }
    aLeft--;
    if (kid->GetType() == nsGkAtoms::textFrame) {
      if (kid->GetSize().width > 0 && kid->StyleVisibility()->IsVisible()) {
        aAll++;
        aLight += JihadDark::Luminance(kid->StyleColor()->mColor) >= 0.25f;
      }
      continue;
    }
    CountWords(kid, aLeft, aLight, aAll);
  }
}

static double
Area(const nsSize& aSize)
{
  return double(aSize.width) * aSize.height;
}

/* static */ uint8_t
JihadDark::Covering(nsIPresShell* aShell)
{
  nsIFrame* frame = aShell->FrameConstructor()->GetRootElementStyleFrame();
  nsIScrollableFrame* scroll = aShell->GetRootScrollFrameAsScrollable();
  if (!frame || !scroll || !scroll->GetScrolledFrame()) {
    return eNone;
  }
  const double most =
    0.6 * Area(scroll->GetScrolledFrame()->GetScrollableOverflowRect().Size());
  nsIFrame* covers = nullptr;
  for (uint32_t deep = 0; deep < 24 && most > 0; deep++) {
    // The one box, if any, that what covers the page is in. (Its own size may
    // be a screen's while what is in it goes on.)
    nsIFrame* in = nullptr;
    uint32_t left = 64;
    for (nsIFrame::ChildListIterator lists(frame); !lists.IsDone() && !in; lists.Next()) {
      if (lists.CurrentID() != nsIFrame::kPrincipalList &&
          lists.CurrentID() != nsIFrame::kAbsoluteList) {
        continue;
      }
      for (nsIFrame* kid : lists.CurrentList()) {
        if (left == 0) {
          break;
        }
        left--;
        if (Area(kid->GetScrollableOverflowRect().Size()) >= most &&
            kid->StyleVisibility()->IsVisible() &&
            kid->StyleEffects()->mOpacity >= 0.5f) {
          in = kid;
          break;
        }
      }
      if (left == 0) {
        break;
      }
    }
    if (!in) {
      break;
    }
    frame = in;
    if (!in->IsFrameOfType(nsIFrame::eReplaced) && Area(in->GetSize()) >= most &&
        NS_GET_A(in->StyleBackground()->mBackgroundColor) >= 250 &&
        (!covers || Area(in->GetSize()) >= 0.9 * Area(covers->GetSize()))) {
      // (one inside another speaks for the page only when it hides that)
      covers = in;
    }
  }
  if (!covers) {
    return eNone;
  }
  // (The body's ground is the canvas's when the root has none, and what the
  // canvas says is known.)
  if (covers->GetContent() && covers->GetContent()->IsHTMLElement(nsGkAtoms::body) &&
      aShell->FrameConstructor()->GetRootElementStyleFrame()->StyleBackground()->IsTransparent()) {
    return eNone;
  }
  if (Luminance(covers->StyleBackground()->mBackgroundColor) > 0.1f) {
    return eLight;
  }
  uint32_t left = 400, light = 0, all = 0;
  CountWords(covers, left, light, all);
  return all && light * 2 >= all ? eDark : eLight;
}

// ---- pictures ----

/* static */ bool
JihadDark::Vanishes(gfx::SourceSurface* aPicture)
{
  if (!aPicture || aPicture->GetFormat() != gfx::SurfaceFormat::B8G8R8A8) {
    return false;
  }
  RefPtr<gfx::DataSourceSurface> data = aPicture->GetDataSurface();
  gfx::DataSourceSurface::MappedSurface map;
  if (!data || !data->Map(gfx::DataSourceSurface::READ, &map)) {
    return false;
  }
  const gfx::IntSize size = data->GetSize();
  const int32_t stepX = std::max(1, size.width / 64);
  const int32_t stepY = std::max(1, size.height / 64);
  uint32_t all = 0, seen = 0, dark = 0;
  for (int32_t y = stepY / 2; y < size.height; y += stepY) {
    const uint32_t* row = reinterpret_cast<const uint32_t*>(map.mData + y * map.mStride);
    for (int32_t x = stepX / 2; x < size.width; x += stepX) {
      const uint32_t p = row[x];
      const uint32_t a = p >> 24;
      all++;
      if (a < 96) {
        continue;
      }
      seen++;
      const nscolor c = NS_RGB(std::min(255u, ((p >> 16) & 0xff) * 255 / a),
                               std::min(255u, ((p >> 8) & 0xff) * 255 / a),
                               std::min(255u, (p & 0xff) * 255 / a));
      if (Luminance(c) <= 0.13f) {
        dark++;
      }
    }
  }
  data->Unmap();
  return seen >= 4 && (all - seen) * 20 >= all && dark * 10 >= seen * 3;
}

/* static */ bool
JihadDark::Covers(gfx::SourceSurface* aPicture)
{
  if (!aPicture) {
    return false;
  }
  if (aPicture->GetFormat() != gfx::SurfaceFormat::B8G8R8A8) {
    return aPicture->GetFormat() == gfx::SurfaceFormat::B8G8R8X8;
  }
  RefPtr<gfx::DataSourceSurface> data = aPicture->GetDataSurface();
  gfx::DataSourceSurface::MappedSurface map;
  if (!data || !data->Map(gfx::DataSourceSurface::READ, &map)) {
    return false;
  }
  const gfx::IntSize size = data->GetSize();
  const int32_t stepX = std::max(1, size.width / 32);
  const int32_t stepY = std::max(1, size.height / 32);
  uint32_t all = 0, seen = 0;
  for (int32_t y = stepY / 2; y < size.height; y += stepY) {
    const uint32_t* row = reinterpret_cast<const uint32_t*>(map.mData + y * map.mStride);
    for (int32_t x = stepX / 2; x < size.width; x += stepX) {
      all++;
      seen += (row[x] >> 24) >= 128;
    }
  }
  data->Unmap();
  return all && seen * 10 >= all * 6;
}

/* static */ already_AddRefed<gfx::SourceSurface>
JihadDark::Light(gfx::SourceSurface* aPicture)
{
  const int32_t kSmall = 128;   // (a sign of 32 on a page drawn larger)
  if (!aPicture || aPicture->GetSize().width > kSmall ||
      aPicture->GetSize().height > kSmall) {
    return nullptr;
  }
  RefPtr<gfx::DataSourceSurface> from = aPicture->GetDataSurface();
  if (!from) {
    return nullptr;
  }
  RefPtr<gfx::DataSourceSurface> to =
    gfx::Factory::CreateDataSourceSurface(from->GetSize(), gfx::SurfaceFormat::B8G8R8A8);
  if (!to) {
    return nullptr;
  }
  gfx::DataSourceSurface::ScopedMap in(from, gfx::DataSourceSurface::READ);
  gfx::DataSourceSurface::ScopedMap out(to, gfx::DataSourceSurface::WRITE);
  if (!in.IsMapped() || !out.IsMapped()) {
    return nullptr;
  }
  uint32_t seen = 0, bare = 0;
  for (int32_t y = 0; y < from->GetSize().height; y++) {
    const uint32_t* row = reinterpret_cast<const uint32_t*>(in.GetData() + y * in.GetStride());
    uint32_t* made = reinterpret_cast<uint32_t*>(out.GetData() + y * out.GetStride());
    for (int32_t x = 0; x < from->GetSize().width; x++) {
      const uint32_t a = row[x] >> 24;
      // What is left of the white is how little of the sign lies there.
      const uint32_t r = (row[x] >> 16) & 0xff, g = (row[x] >> 8) & 0xff, b = row[x] & 0xff;
      const uint32_t most = std::min(a, std::max(r, std::max(g, b)));
      if (most - std::min(most, std::min(r, std::min(g, b))) > 24) {
        return nullptr;
      }
      const uint32_t there = a - most;
      if (a >= 96) {
        seen++;
        bare += there * 5 < a;
      }
      const uint32_t l = 0xe2 * there / 255;
      made[x] = there << 24 | l << 16 | l << 8 | l;
    }
  }
  // White drawn in the sign itself (a letter on a black disc) would be lost.
  if (bare * 10 > seen) {
    return nullptr;
  }
  return to.forget();
}

// ---- drawings in the page ----

struct Shapes
{
  uint32_t mLeft;          // how many more are looked at
  uint32_t mDark, mOther;
  double mBare;            // of the dark ones that lie on nothing drawn before
  bool mPage;              // a piece of page is in it
  AutoTArray<nsRect, 16> mGrounds;
  nsTHashtable<nsVoidPtrHashKey>* mBareOnes;

  void AddGround(const nsRect& aRect)
  {
    if (mGrounds.Length() < 64) {
      mGrounds.AppendElement(aRect);
      return;
    }
    nsRect* least = &mGrounds[0];
    for (nsRect& one : mGrounds) {
      if (Area(one.Size()) < Area(least->Size())) {
        least = &one;
      }
    }
    if (Area(aRect.Size()) > Area(least->Size())) {
      *least = aRect;
    }
  }
};

static bool
LookAtShapes(nsIFrame* aFrame, nsIFrame* aOuter, Shapes& aShapes)
{
  for (nsIFrame* kid : aFrame->PrincipalChildList()) {
    if (kid->GetStateBits() & NS_FRAME_IS_NONDISPLAY) {
      continue;
    }
    if (aShapes.mLeft == 0) {
      return false;
    }
    aShapes.mLeft--;
    nsIAtom* type = kid->GetType();
    if (type == nsGkAtoms::svgForeignObjectFrame) {
      aShapes.mPage = true;
      continue;
    }
    if (type == nsGkAtoms::svgImageFrame) {
      aShapes.mOther++;
      aShapes.AddGround(nsLayoutUtils::TransformFrameRectToAncestor(
        kid, kid->GetVisualOverflowRectRelativeToSelf(), aOuter));
      continue;
    }
    if (type == nsGkAtoms::svgGeometryFrame || type == nsGkAtoms::textFrame) {
      const nsStyleSVG* style = kid->StyleSVG();
      bool dark = false, other = false;
      for (auto which : { &nsStyleSVG::mFill, &nsStyleSVG::mStroke }) {
        const nsStyleSVGPaint& paint = style->*which;
        if (paint.Type() == eStyleSVGPaintType_None) {
          continue;
        }
        if (paint.Type() != eStyleSVGPaintType_Color) {
          other = true;
          continue;
        }
        if (NS_GET_A(paint.GetColor()) < 26) {
          continue;
        }
        // (a grey that words are read in on white is none on black)
        (JihadDark::Luminance(paint.GetColor()) <=
           (type == nsGkAtoms::textFrame ? 0.23f : 0.13f) ? dark : other) = true;
      }
      if (!kid->StyleVisibility()->IsVisible() || (!dark && !other)) {
        continue;
      }
      const nsRect at = nsLayoutUtils::TransformFrameRectToAncestor(
        kid, kid->GetVisualOverflowRectRelativeToSelf(), aOuter);
      // A box that fills the drawing is a ground, not a sign.
      if (dark && kid->GetContent()->IsSVGElement(nsGkAtoms::rect) &&
          double(at.width) * at.height >= 0.95 * Area(aOuter->GetSize())) {
        other = true;
      }
      if (other) {
        aShapes.mOther++;
        aShapes.AddGround(at);
      } else {
        aShapes.mDark++;
        bool on = false;
        for (const nsRect& ground : aShapes.mGrounds) {
          if (ground.Contains(at)) {
            on = true;
            break;
          }
        }
        if (!on) {
          aShapes.mBare += double(at.width) * at.height;
          aShapes.mBareOnes->PutEntry(kid);
        }
      }
    }
    if (!LookAtShapes(kid, aOuter, aShapes)) {
      return false;
    }
  }
  return true;
}

/* static */ JihadDark::Drawing
JihadDark::WhatIs(nsSVGOuterSVGFrame* aFrame)
{
  Shapes shapes;
  shapes.mLeft = 400;
  shapes.mDark = shapes.mOther = 0;
  shapes.mBare = 0;
  shapes.mPage = false;
  shapes.mBareOnes = &aFrame->mBareShapes;
  aFrame->mBareShapes.Clear();
  const bool whole = LookAtShapes(aFrame, aFrame, shapes);
  if (shapes.mDark == 0) {
    return eAsItIs;
  }
  if (!whole || shapes.mPage) {
    return ePlate;
  }
  if (shapes.mOther == 0) {
    return eGlyph;
  }
  if (aFrame->mBareShapes.IsEmpty()) {
    return eAsItIs;
  }
  return shapes.mBare * 10 >= Area(aFrame->GetSize()) ? ePlate : eSingly;
}

/* static */ nscolor
JihadDark::Shape(nsIFrame* aFrame, nscolor aColor)
{
  if (!Draws(aFrame->PresContext())) {
    return aColor;
  }
  // By the frames' types: nsSVGUtils::GetOuterSVGFrame goes by a state bit that means something else on a text frame.
  nsIFrame* top = aFrame;
  while (top && top->GetType() != nsGkAtoms::svgOuterSVGFrame) {
    top = top->GetParent();
  }
  nsSVGOuterSVGFrame* outer = static_cast<nsSVGOuterSVGFrame*>(top);
  if (!outer || (outer->mDrawing != eGlyph && outer->mDrawing != eSingly)) {
    return aColor;
  }
  bool bare = outer->mDrawing == eGlyph || outer->mBareShapes.Contains(aFrame);
  for (nsIFrame* up = aFrame; up != outer; up = up->GetParent()) {
    if (up->GetType() == nsGkAtoms::svgMaskFrame) {
      return aColor;   // no colour but how much is seen
    }
    if (up->GetType() == nsGkAtoms::svgMarkerFrame) {
      bare = true;     // the head of an arrow, at the end of a line
    }
  }
  return bare ? Words(aColor) : aColor;
}

} // namespace mozilla
