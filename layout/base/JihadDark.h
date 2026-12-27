/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/* Pages with no dark design of their own drawn dark, by their colours as they
 * are painted: the page's styles, and what its scripts read of them, stay the
 * page's own. */

#ifndef JihadDark_h_
#define JihadDark_h_

#include "mozilla/Attributes.h"
#include "mozilla/AlreadyAddRefed.h"
#include "nsColor.h"

class nsDisplayList;
class nsDisplayListBuilder;
class nsIDocument;
class nsIFrame;
class nsIPresShell;
class nsPresContext;
class nsSVGOuterSVGFrame;

namespace mozilla {

namespace gfx {
class SourceSurface;
} // namespace gfx

class JihadDark
{
public:
  // Whether a document is one whose colours may be drawn dark: a web page on
  // the screen (no picture, no printout, no page of the browser's own), the
  // preference is on and its site is not one of those left light.
  static bool Wanted(nsIDocument* aDocument);

  // Whether a document's page is of a site the person left light, by
  // browser.display.dark_pages.not (" site site ") or, for private pages, also
  // by browser.display.dark_pages.not.private; not those of
  // browser.display.dark_pages.not.private_dark there. A name stands for the
  // domains under it, "=name" for itself alone. Such a page is told light, too,
  // when it asks prefers-color-scheme.
  static bool LeftLight(nsIDocument* aDocument);

  // Whether the preference is on.
  static bool On();

  // The three kinds of colour. A ground light on the page comes out dark, a
  // ground dark already is left; words come out light, their order of weight
  // kept; lines (borders, rules, outlines) stand between the two. Whatever two
  // colours the page gives, words drawn by Words() on a ground of Ground() have
  // a contrast of 4.5 or more. The alpha stays.
  static nscolor Ground(nscolor aColor);
  static nscolor Words(nscolor aColor);
  static nscolor Line(nscolor aColor);
  // A raised or sunken edge: a field, a button, a box to tick is known by it
  // alone, and the two shades it has are taken from the ground, which is black.
  static nscolor Edge(nscolor aColor);
  // The line round a field, which has to be seen: 3 to 1 on every ground.
  static nscolor FieldLine(nscolor aColor);

  // The relative luminance of WCAG 2, 0 to 1; the alpha is not looked at.
  static float Luminance(nscolor aColor);

  // Whether this page's colours are to be changed by what is painted now:
  // words that lie on a picture keep the colour the page gave them for it.
  static bool Draws(const nsPresContext* aPresContext);
  class MOZ_RAII AutoAsWritten
  {
  public:
    explicit AutoAsWritten(bool aAsWritten) : mWas(sAsWritten)
    {
      sAsWritten = sAsWritten || aAsWritten;
    }
    ~AutoAsWritten() { sAsWritten = mWas; }
  private:
    const bool mWas;
  };
  // A gradient that is seen through letters (background-clip: text) is theirs.
  static nscolor Stop(nscolor aColor)
  {
    return sAsWords ? Words(aColor) : Ground(aColor);
  }
  class MOZ_RAII AutoAsWords
  {
  public:
    explicit AutoAsWords(bool aAsWords) : mWas(sAsWords)
    {
      sAsWords = aAsWords;
    }
    ~AutoAsWords() { sAsWords = mWas; }
  private:
    const bool mWas;
  };

  // Many pages leave the canvas as it is and give their ground to a box that
  // covers most of the page: whether there is such a box, and whether it is dark
  // with light words on it.
  enum : uint8_t { eNone, eLight, eDark };
  static uint8_t Covering(nsIPresShell* aShell);

  // Tells every text in a page's display list whether an opaque picture (or a
  // film) is what lies behind it.
  static void NoteWhatWordsLieOn(nsDisplayListBuilder* aBuilder,
                                 nsDisplayList* aList);

  // Whether a picture is one that is not seen on a dark ground: clear at
  // places, and much of the rest dark. It is given a light plate.
  static bool Vanishes(gfx::SourceSurface* aPicture);
  // Whether a picture that is clear at places (a button's rounded corners) is
  // there for the most part all the same: what words over it lie on.
  static bool Covers(gfx::SourceSurface* aPicture);
  // Such a picture when it is a small sign in black and grey (a list's arrow,
  // a tick): its shape in light. Null for any other.
  static already_AddRefed<gfx::SourceSurface> Light(gfx::SourceSurface* aPicture);
  static nscolor Plate() { return NS_RGB(0xe2, 0xe2, 0xe2); }

  // A drawing in the page (<svg>): eGlyph when every colour in it is dark, as a
  // letter is, and it is drawn light as a letter is; ePlate when much of its
  // dark parts lies bare on the page beside others that are not dark, or when it
  // is too large to be looked through or holds a piece of page (foreignObject);
  // eSingly when only a little does (the axes and the labels of a chart): those
  // are drawn light one by one.
  enum Drawing : uint8_t { eAsItIs, eGlyph, ePlate, eSingly };
  static Drawing WhatIs(nsSVGOuterSVGFrame* aFrame);
  // The colour a shape in such a drawing is painted in.
  static nscolor Shape(nsIFrame* aFrame, nscolor aColor);

private:
  static bool sAsWritten;
  static bool sAsWords;
};

} // namespace mozilla

#endif
