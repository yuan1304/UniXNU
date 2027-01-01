/** @file
  sheng graphical dual-boot menu theme.

  A card-based boot selector rendered on the GOP framebuffer: wallpaper
  background (JPEG from the ESP payload volume), glass cards for macOS and
  HyperOS, bottom action bar and a settings page. Settings persist in a UEFI
  variable. Controls: volume +/- to move, power key/Enter to confirm, 1/2 to
  boot directly, D to set the default system, C to reset settings.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"
#include <Guid/FileInfo.h>
#include "ShengBootFlag.h"
#include "picojpeg.h"

#define SUI_W 1524
#define SUI_H 1016
#define SUI_TICK_MS 50
#define SUI_MAX_WALLS 16

typedef struct {
  UINT8  R;
  UINT8  G;
  UINT8  B;
  UINT8  A;
} SUI_RGBA;

typedef struct {
  UINT32 Magic;
  UINT32 Ver;
  UINT32 Count;
  UINT32 MetricCount;
  UINT32 GlyphBytes;
  UINT32 BlobSize;
} SUI_FONT_HDR;

typedef struct {
  UINT16 Px;
  UINT16 Ascent;
  UINT16 Descent;
  UINT16 Line;
} SUI_FONT_METRIC;

typedef struct {
  UINT16 Px;
  UINT16 Adv;
  UINT16 W;
  UINT16 H;
  INT16  Left;
  INT16  Top;
  UINT32 Cp;
  UINT32 Off;
} SUI_FONT_GLYPH;

typedef struct {
  UINT32 Id;
  UINT32 W;
  UINT32 H;
  UINT32 Off;
} SUI_ICON;

#pragma pack(1)
typedef struct {
  UINT32 Magic;
  UINT16 Ver;
  UINT8  DefaultAndroid;
  UINT8  DynamicBg;
  UINT8  WallIndex;
  UINT8  Reserved[3];
} SUI_PERSIST;
#pragma pack()

#define SUI_CFG_MAGIC 0x49554253U /* 'SBUI' */
#define SUI_CFG_VER   1U

typedef enum {
  SUI_SCREEN_MAIN = 0,
  SUI_SCREEN_SETTINGS = 1
} SUI_SCREEN;

typedef struct {
  // graphics
  EFI_GRAPHICS_OUTPUT_PROTOCOL    *Gop;
  UINT32                          W;
  UINT32                          H;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL   *Back;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL   *Bg;
  UINT8                           *Glow; /* 128x128 alpha mask */
  INTN                            AnimStep;
  // assets
  EFI_HANDLE                      Volume;
  UINT8                           *Font;
  UINTN                           FontSize;
  UINTN                           GlyphCount;
  UINTN                           MetricCount;
  SUI_FONT_GLYPH                  *Glyphs;
  SUI_FONT_METRIC                 *Metrics;
  UINT8                           *FontBlob;
  UINT8                           *Icons;
  UINTN                           IconsSize;
  UINTN                           IconCount;
  // wallpapers
  CHAR16                          WallNames[SUI_MAX_WALLS][64];
  UINTN                           WallCount;
  UINT8                           *WallRgb;
  UINT32                          WallW;
  UINT32                          WallH;
  INTN                            WallIndex;
  // settings (saved + staged)
  SUI_PERSIST                     Cfg;
  SUI_PERSIST                     Stg;
  // ui state
  SUI_SCREEN                      Screen;
  INTN                            Focus;
  INTN                            SetFocus;
  CHAR16                          Toast[96];
  UINTN                           ToastTicks;
  BOOLEAN                         Countdown;
  INTN                            CountdownMs;
  // entries
  INTN                            MacIdx;
  INTN                            HyperIdx;
  INTN                            FastIdx;
  INTN                            ShutIdx;
  INTN                            ResetIdx;
  UNIXNU_CONFIG                   *Config;
  CHAR16                          Fail[80];
} SUI;

static EFI_GUID gSuiVarGuid = { 0x7b3f1c2d, 0x9a64, 0x4d21, { 0x8e, 0x5b, 0x6a, 0x11, 0xc4, 0x52, 0x9f, 0x31 } };

static CONST SUI_RGBA kWhite   = { 255, 255, 255, 255 };
static CONST SUI_RGBA kText    = { 244, 247, 255, 255 };
static CONST SUI_RGBA kSoft    = { 214, 222, 240, 200 };
static CONST SUI_RGBA kDim     = { 190, 200, 222, 170 };

/* ------------------------------------------------------------------------- */
/* basic math                                                                */
/* ------------------------------------------------------------------------- */

static UINT64
Isqrt64 (
  IN UINT64  v
  )
{
  UINT64  r;
  UINT64  bit;

  r = 0;
  bit = 1ULL << 62;
  while (bit > v) {
    bit >>= 2;
  }

  while (bit != 0) {
    if (v >= r + bit) {
      v -= r + bit;
      r  = (r >> 1) + bit;
    } else {
      r >>= 1;
    }

    bit >>= 2;
  }

  return r;
}

static INTN
Sx (
  IN SUI    *S,
  IN INTN   v
  )
{
  return (INTN)(((INT64)v * (INT64)S->W + (SUI_W / 2)) / SUI_W);
}

static INTN
Sy (
  IN SUI    *S,
  IN INTN   v
  )
{
  return (INTN)(((INT64)v * (INT64)S->H + (SUI_H / 2)) / SUI_H);
}

static INTN
FScale (
  IN SUI    *S,
  IN INTN   v
  )
{
  INT64  den;

  den = (INT64)SUI_W * 2;
  return (INTN)(((INT64)v * (INT64)S->W + den / 2) / den);
}

/* ------------------------------------------------------------------------- */
/* pixel drawing                                                             */
/* ------------------------------------------------------------------------- */

static VOID
BlendPx (
  IN SUI   *S,
  IN INTN  x,
  IN INTN  y,
  IN UINT8 r,
  IN UINT8 g,
  IN UINT8 b,
  IN UINT32 a
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *p;
  UINT32                          ia;
  UINT32                          ri;
  UINT32                          gi;
  UINT32                          bi;

  if ((x < 0) || (y < 0) || (x >= (INTN)S->W) || (y >= (INTN)S->H) || (a == 0)) {
    return;
  }

  p = &S->Back[(UINTN)y * S->W + (UINTN)x];
  if (a >= 255) {
    p->Blue     = b;
    p->Green    = g;
    p->Red      = r;
    p->Reserved = 255;
    return;
  }

  ia = 255 - a;
  ri = ((UINT32)p->Red * ia + (UINT32)r * a + 127) / 255;
  gi = ((UINT32)p->Green * ia + (UINT32)g * a + 127) / 255;
  bi = ((UINT32)p->Blue * ia + (UINT32)b * a + 127) / 255;
  p->Red   = (UINT8)ri;
  p->Green = (UINT8)gi;
  p->Blue  = (UINT8)bi;
}

static VOID
AddPx (
  IN SUI   *S,
  IN INTN  x,
  IN INTN  y,
  IN UINT8 r,
  IN UINT8 g,
  IN UINT8 b,
  IN UINT32 a
  )
{
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *p;
  UINT32                          ri;
  UINT32                          gi;
  UINT32                          bi;

  if ((x < 0) || (y < 0) || (x >= (INTN)S->W) || (y >= (INTN)S->H) || (a == 0)) {
    return;
  }

  p  = &S->Back[(UINTN)y * S->W + (UINTN)x];
  ri = (UINT32)p->Red + (UINT32)r * a / 255;
  gi = (UINT32)p->Green + (UINT32)g * a / 255;
  bi = (UINT32)p->Blue + (UINT32)b * a / 255;
  p->Red   = (UINT8)(ri > 255 ? 255 : ri);
  p->Green = (UINT8)(gi > 255 ? 255 : gi);
  p->Blue  = (UINT8)(bi > 255 ? 255 : bi);
}

static VOID
FillRectDev (
  IN SUI   *S,
  IN INTN  x,
  IN INTN  y,
  IN INTN  w,
  IN INTN  h,
  IN UINT8 r,
  IN UINT8 g,
  IN UINT8 b,
  IN UINT32 a
  )
{
  INTN  ix;
  INTN  iy;

  for (iy = y; iy < y + h; iy++) {
    for (ix = x; ix < x + w; ix++) {
      BlendPx (S, ix, iy, r, g, b, a);
    }
  }
}

static UINT8
RoundCov (
  IN INTN  px,
  IN INTN  py,
  IN INTN  x,
  IN INTN  y,
  IN INTN  w,
  IN INTN  h,
  IN INTN  rad
  )
{
  INTN    dx;
  INTN    dy;
  UINT64  d;

  if ((rad <= 0) || ((px >= x + rad) && (px < x + w - rad)) || ((py >= y + rad) && (py < y + h - rad))) {
    return 255;
  }

  dx = 0;
  dy = 0;
  if (px < x + rad) {
    dx = (x + rad) - px;
  } else if (px >= x + w - rad) {
    dx = px - (x + w - rad - 1);
  }

  if (py < y + rad) {
    dy = (y + rad) - py;
  } else if (py >= y + h - rad) {
    dy = py - (y + h - rad - 1);
  }

  if ((dx <= 0) && (dy <= 0)) {
    return 255;
  }

  d = Isqrt64 ((UINT64)dx * (UINT64)dx + (UINT64)dy * (UINT64)dy);
  if (d <= (UINT64)(rad - 1)) {
    return 255;
  }

  if (d >= (UINT64)(rad + 1)) {
    return 0;
  }

  return (UINT8)((255 * (rad + 1 - (INTN)d)) / 2);
}

static VOID
FillRoundDev (
  IN SUI   *S,
  IN INTN  x,
  IN INTN  y,
  IN INTN  w,
  IN INTN  h,
  IN INTN  rad,
  IN UINT8 r,
  IN UINT8 g,
  IN UINT8 b,
  IN UINT32 a
  )
{
  INTN  ix;
  INTN  iy;
  INTN  x0;
  INTN  y0;
  INTN  x1;
  INTN  y1;
  INTN  cov;

  x0 = x < 0 ? 0 : x;
  y0 = y < 0 ? 0 : y;
  x1 = x + w > (INTN)S->W ? (INTN)S->W : x + w;
  y1 = y + h > (INTN)S->H ? (INTN)S->H : y + h;
  for (iy = y0; iy < y1; iy++) {
    for (ix = x0; ix < x1; ix++) {
      cov = RoundCov (ix, iy, x, y, w, h, rad);
      if (cov != 0) {
        BlendPx (S, ix, iy, r, g, b, (a * (UINT32)cov) / 255);
      }
    }
  }
}

static VOID
BorderRoundDev (
  IN SUI   *S,
  IN INTN  x,
  IN INTN  y,
  IN INTN  w,
  IN INTN  h,
  IN INTN  rad,
  IN INTN  thick,
  IN UINT8 r,
  IN UINT8 g,
  IN UINT8 b,
  IN UINT32 a
  )
{
  INTN  ix;
  INTN  iy;
  INTN  inner;
  INTN  co;
  INTN  ci;
  INTN  cov;

  inner = rad > thick ? rad - thick : 0;
  for (iy = y; iy < y + h; iy++) {
    for (ix = x; ix < x + w; ix++) {
      co = RoundCov (ix, iy, x, y, w, h, rad);
      if (co == 0) {
        continue;
      }

      ci = RoundCov (ix, iy, x + thick, y + thick, w - 2 * thick, h - 2 * thick, inner);
      cov = co - ci;
      if (cov > 0) {
        BlendPx (S, ix, iy, r, g, b, (a * (UINT32)cov) / 255);
      }
    }
  }
}

/* logical-coordinate wrappers */
static VOID
LFillRound (
  IN SUI      *S,
  IN INTN     lx,
  IN INTN     ly,
  IN INTN     lw,
  IN INTN     lh,
  IN INTN     lrad,
  IN UINT8    r,
  IN UINT8    g,
  IN UINT8    b,
  IN UINT32   a
  )
{
  FillRoundDev (S, Sx (S, lx), Sy (S, ly), Sx (S, lx + lw) - Sx (S, lx), Sy (S, ly + lh) - Sy (S, ly), Sx (S, lrad), r, g, b, a);
}

static VOID
LBorderRound (
  IN SUI      *S,
  IN INTN     lx,
  IN INTN     ly,
  IN INTN     lw,
  IN INTN     lh,
  IN INTN     lrad,
  IN INTN     lthick,
  IN UINT8    r,
  IN UINT8    g,
  IN UINT8    b,
  IN UINT32   a
  )
{
  BorderRoundDev (S, Sx (S, lx), Sy (S, ly), Sx (S, lx + lw) - Sx (S, lx), Sy (S, ly + lh) - Sy (S, ly), Sx (S, lrad), Sx (S, lthick) > 0 ? Sx (S, lthick) : 1, r, g, b, a);
}

/* ------------------------------------------------------------------------- */
/* assets: font + icons                                                      */
/* ------------------------------------------------------------------------- */

static BOOLEAN
SuiLoadAssets (
  IN OUT SUI  *S
  )
{
  EFI_STATUS   Status;
  EFI_HANDLE   *Handles;
  UINTN        Count;
  UINTN        i;
  VOID         *Buf;
  UINTN        Size;
  SUI_FONT_HDR *Hdr;
  UINTN        GlyphOff;
  UINTN        MetricOff;

  Handles = NULL;
  Count   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return FALSE;
  }

  for (i = 0; i < Count; i++) {
    Buf  = NULL;
    Size = 0;
    if (EFI_ERROR (UniXNUReadFile (Handles[i], L"\\EFI\\sheng\\bootui\\font.bin", &Buf, &Size)) || (Buf == NULL) || (Size < sizeof (SUI_FONT_HDR))) {
      continue;
    }

    Hdr = (SUI_FONT_HDR *)Buf;
    if ((Hdr->Magic != 0x31464853U) || (Hdr->Ver != 1U) || (Hdr->Count == 0U)) {
      FreePool (Buf);
      continue;
    }

    GlyphOff  = sizeof (SUI_FONT_HDR) + (UINTN)Hdr->MetricCount * sizeof (SUI_FONT_METRIC);
    MetricOff = sizeof (SUI_FONT_HDR);
    if (GlyphOff + (UINTN)Hdr->Count * sizeof (SUI_FONT_GLYPH) > Size) {
      FreePool (Buf);
      continue;
    }

    S->Volume      = Handles[i];
    S->Font        = (UINT8 *)Buf;
    S->FontSize    = Size;
    S->GlyphCount  = Hdr->Count;
    S->MetricCount = Hdr->MetricCount;
    S->Metrics     = (SUI_FONT_METRIC *)(S->Font + MetricOff);
    S->Glyphs      = (SUI_FONT_GLYPH *)(S->Font + GlyphOff);
    S->FontBlob    = S->Font + GlyphOff + (UINTN)Hdr->Count * sizeof (SUI_FONT_GLYPH);
    break;
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }

  if (S->Font == NULL) {
    return FALSE;
  }

  Buf  = NULL;
  Size = 0;
  if (!EFI_ERROR (UniXNUReadFile (S->Volume, L"\\EFI\\sheng\\bootui\\icons.bin", &Buf, &Size)) && (Buf != NULL) && (Size >= 12U)) {
    UINT32  *H = (UINT32 *)Buf;
    if (H[0] == 0x31494853U) { /* 'SHI1' */
      S->Icons     = (UINT8 *)Buf;
      S->IconsSize = Size;
      S->IconCount = H[2];
    } else {
      FreePool (Buf);
    }
  }

  return TRUE;
}

static SUI_FONT_METRIC *
SuiMetric (
  IN SUI   *S,
  IN UINT16 Px
  )
{
  UINTN  i;

  for (i = 0; i < S->MetricCount; i++) {
    if (S->Metrics[i].Px == Px) {
      return &S->Metrics[i];
    }
  }

  return NULL;
}

static SUI_FONT_GLYPH *
SuiGlyph (
  IN SUI     *S,
  IN UINT16  Px,
  IN UINT32  Cp
  )
{
  UINTN           lo;
  UINTN           hi;
  UINTN           mid;
  UINT64          key;
  SUI_FONT_GLYPH *g;

  key = ((UINT64)Px << 32) | Cp;
  lo  = 0;
  hi  = S->GlyphCount;
  while (lo < hi) {
    mid = (lo + hi) / 2;
    g   = &S->Glyphs[mid];
    if ((((UINT64)g->Px << 32) | g->Cp) == key) {
      return g;
    }

    if ((((UINT64)g->Px << 32) | g->Cp) < key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }

  return NULL;
}

static INTN
TextWidth (
  IN SUI        *S,
  IN CONST CHAR16 *Str,
  IN UINT16     Px
  )
{
  INTN            w;
  SUI_FONT_GLYPH  *g;

  w = 0;
  while ((Str != NULL) && (*Str != 0)) {
    g = SuiGlyph (S, Px, (UINT32)*Str);
    if (g != NULL) {
      w += FScale (S, g->Adv);
    }

    Str++;
  }

  return (w * SUI_W + (S->W / 2)) / (S->W != 0 ? S->W : 1);
}

static VOID
DrawGlyph (
  IN SUI    *S,
  IN SUI_FONT_GLYPH *G,
  IN INTN   dx,
  IN INTN   dy,
  IN UINT8  r,
  IN UINT8  g,
  IN UINT8  b,
  IN UINT32 a
  )
{
  UINT8  *src;
  INTN   dw;
  INTN   dh;
  INTN   ix;
  INTN   iy;
  INTN   sx;
  INTN   sy;
  UINT32 pa;

  if ((G == NULL) || (G->W == 0) || (G->H == 0)) {
    return;
  }

  dw = FScale (S, G->W);
  dh = FScale (S, G->H);
  if ((dw <= 0) || (dh <= 0)) {
    return;
  }

  src = S->FontBlob + G->Off;
  for (iy = 0; iy < dh; iy++) {
    sy = (iy * (INTN)G->H) / dh;
    for (ix = 0; ix < dw; ix++) {
      sx = (ix * (INTN)G->W) / dw;
      pa = src[(UINTN)sy * G->W + (UINTN)sx];
      if (pa != 0) {
        BlendPx (S, dx + ix, dy + iy, r, g, b, (pa * a) / 255);
      }
    }
  }
}

/* align: 0 left, 1 center, 2 right */
static INTN
DrawText (
  IN SUI        *S,
  IN CONST CHAR16 *Str,
  IN INTN       lx,
  IN INTN       ly,
  IN UINT16     Px,
  IN UINT8      r,
  IN UINT8      g,
  IN UINT8      b,
  IN UINT8      a,
  IN INTN       Align
  )
{
  SUI_FONT_GLYPH   *gl;
  SUI_FONT_METRIC  *mt;
  INTN             total;
  INTN             pen;
  INTN             i;
  INTN             len;
  const CHAR16     *p;

  if ((Str == NULL) || (S->Font == NULL)) {
    return 0;
  }

  len   = 0;
  total = 0;
  p     = Str;
  while (*p != 0) {
    gl = SuiGlyph (S, Px, (UINT32)*p);
    if ((gl != NULL) && (gl->Adv != 0)) {
      total += FScale (S, gl->Adv);
    }

    len++;
    p++;
  }

  mt  = SuiMetric (S, Px);
  pen = Sx (S, lx);
  if (Align == 1) {
    pen -= total / 2;
  } else if (Align == 2) {
    pen -= total;
  }

  for (i = 0; i < len; i++) {
    gl = SuiGlyph (S, Px, (UINT32)Str[i]);
    if (gl != NULL) {
      DrawGlyph (S, gl, pen + FScale (S, gl->Left), Sy (S, ly) + FScale (S, gl->Top), r, g, b, a);
      pen += FScale (S, gl->Adv);
    }
  }

  (void)mt;
  return (total * SUI_W + (S->W / 2)) / (S->W != 0 ? S->W : 1);
}

static SUI_ICON *
SuiFindIcon (
  IN SUI   *S,
  IN UINT32 Id
  )
{
  UINT32  i;

  if (S->Icons == NULL) {
    return NULL;
  }

  for (i = 0; i < S->IconCount; i++) {
    SUI_ICON  *ic = (SUI_ICON *)(S->Icons + 12) + i;
    if (ic->Id == Id) {
      return ic;
    }
  }

  return NULL;
}

static VOID
DrawIcon (
  IN SUI   *S,
  IN UINT32 Id,
  IN INTN  lx,
  IN INTN  ly,
  IN INTN  lsize,
  IN UINT32 alphaMul
  )
{
  SUI_ICON  *ic;
  INTN      dx;
  INTN      dy;
  INTN      dw;
  INTN      dh;
  INTN      ix;
  INTN      iy;
  UINT8     *src;
  UINT8     *px;
  INTN      sx;
  INTN      sy;
  UINT32    a;

  ic = SuiFindIcon (S, Id);
  if (ic == NULL) {
    return;
  }

  dx = Sx (S, lx);
  dy = Sy (S, ly);
  dw = Sx (S, lx + lsize) - dx;
  dh = Sy (S, ly + lsize) - dy;
  if ((dw <= 0) || (dh <= 0)) {
    return;
  }

  src = S->Icons + 12 + S->IconCount * sizeof (SUI_ICON) + ic->Off;
  for (iy = 0; iy < dh; iy++) {
    sy = (iy * (INTN)ic->H) / dh;
    for (ix = 0; ix < dw; ix++) {
      sx = (ix * (INTN)ic->W) / dw;
      px = src + ((UINTN)sy * ic->W + (UINTN)sx) * 4;
      a  = px[3];
      if (a != 0) {
        BlendPx (S, dx + ix, dy + iy, px[2], px[1], px[0], (a * alphaMul) / 255);
      }
    }
  }
}

/* ------------------------------------------------------------------------- */
/* wallpapers (JPG via picojpeg)                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
  CONST UINT8  *Data;
  UINTN        Size;
  UINTN        Pos;
} SUI_JPG_STREAM;

static UINT8
SuiJpgRead (
  UINT8  *pBuf,
  UINT8  bufSize,
  UINT8  *pRead,
  VOID   *ctx
  )
{
  SUI_JPG_STREAM  *st;
  UINTN           rem;
  UINTN           n;

  st  = ctx;
  rem = st->Size - st->Pos;
  n   = rem < bufSize ? rem : bufSize;
  if (n != 0) {
    CopyMem (pBuf, st->Data + st->Pos, n);
    st->Pos += n;
  }

  *pRead = (UINT8)n;
  return (n == 0) ? PJPG_STREAM_READ_ERROR : 0;
}

static BOOLEAN
SuiDecodeJpeg (
  IN  UINT8  *File,
  IN  UINTN  FileSize,
  OUT UINT8  **Rgb,
  OUT UINT32 *OutW,
  OUT UINT32 *OutH
  )
{
  SUI_JPG_STREAM    st;
  pjpeg_image_info_t info;
  UINT8             status;
  UINT8             *img;
  INTN              mcu_x;
  INTN              mcu_y;
  UINTN             row_pitch;

  *Rgb  = NULL;
  *OutW = 0;
  *OutH = 0;
  st.Data = File;
  st.Size = FileSize;
  st.Pos  = 0;
  ZeroMem (&info, sizeof (info));
  status = pjpeg_decode_init (&info, SuiJpgRead, &st, 0);
  if (status != 0) {
    return FALSE;
  }

  if ((info.m_width <= 0) || (info.m_height <= 0) || (info.m_width > 4096) || (info.m_height > 4096) || (info.m_comps != 3)) {
    return FALSE;
  }

  row_pitch = (UINTN)info.m_width * 3;
  img       = AllocatePool (row_pitch * (UINTN)info.m_height);
  if (img == NULL) {
    return FALSE;
  }

  for (mcu_y = 0; mcu_y < info.m_MCUSPerCol; mcu_y++) {
    for (mcu_x = 0; mcu_x < info.m_MCUSPerRow; mcu_x++) {
      UINT8  r;
      UINT8  g;
      UINT8  b;
      INTN   by;
      INTN   bx;

      status = pjpeg_decode_mcu ();
      if (status != 0) {
        if (status == PJPG_NO_MORE_BLOCKS) {
          goto done;
        }

        FreePool (img);
        return FALSE;
      }

      for (by = 0; by < info.m_MCUHeight; by += 8) {
        for (bx = 0; bx < info.m_MCUWidth; bx += 8) {
          UINTN  src_ofs = (UINTN)(bx * 8) + (UINTN)(by * 16);
          INTN   gy;

          for (gy = 0; gy < 8; gy++) {
            INTN  py = mcu_y * info.m_MCUHeight + by + gy;
            INTN  gx;

            if (py >= info.m_height) {
              continue;
            }

            for (gx = 0; gx < 8; gx++) {
              INTN  px = mcu_x * info.m_MCUWidth + bx + gx;
              UINT8 *dst;

              if (px >= info.m_width) {
                continue;
              }

              r = info.m_pMCUBufR[src_ofs + (UINTN)gy * 8 + (UINTN)gx];
              g = info.m_pMCUBufG[src_ofs + (UINTN)gy * 8 + (UINTN)gx];
              b = info.m_pMCUBufB[src_ofs + (UINTN)gy * 8 + (UINTN)gx];
              dst = img + (UINTN)py * row_pitch + (UINTN)px * 3;
              dst[0] = r;
              dst[1] = g;
              dst[2] = b;
            }
          }
        }
      }
    }
  }

done:
  *Rgb  = img;
  *OutW = (UINT32)info.m_width;
  *OutH = (UINT32)info.m_height;
  return TRUE;
}

static BOOLEAN
SuiSuffixEq (
  IN CONST CHAR16  *Name,
  IN CONST CHAR16  *Suffix
  )
{
  UINTN  nl;
  UINTN  sl;
  UINTN  i;
  CHAR16 a;
  CHAR16 b;

  nl = StrLen (Name);
  sl = StrLen (Suffix);
  if (nl < sl) {
    return FALSE;
  }

  for (i = 0; i < sl; i++) {
    a = Name[nl - sl + i];
    b = Suffix[i];
    if ((a >= L'A') && (a <= L'Z')) {
      a = (CHAR16)(a + (L'a' - L'A'));
    }

    if ((b >= L'A') && (b <= L'Z')) {
      b = (CHAR16)(b + (L'a' - L'A'));
    }

    if (a != b) {
      return FALSE;
    }
  }

  return TRUE;
}

static BOOLEAN
SuiIsJpegName (
  IN CONST CHAR16  *Name
  )
{
  return SuiSuffixEq (Name, L".jpg") || SuiSuffixEq (Name, L".jpeg");
}

static VOID
SuiScanWallpapers (
  IN OUT SUI  *S
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *Dir;
  UINT8                            Buf[0x400];
  UINTN                            sz;
  EFI_FILE_INFO                    *Fi;
  UINTN                            i;
  UINTN                            j;

  S->WallCount = 0;
  if (S->Volume == NULL) {
    return;
  }

  if (EFI_ERROR (gBS->HandleProtocol (S->Volume, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
    return;
  }

  Root = NULL;
  if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
    return;
  }

  Dir = NULL;
  if (!EFI_ERROR (Root->Open (Root, &Dir, L"\\EFI\\sheng\\bootui\\wallpapers", EFI_FILE_MODE_READ, 0))) {
    for (;;) {
      sz = sizeof (Buf);
      if (EFI_ERROR (Dir->Read (Dir, &sz, Buf)) || (sz == 0) || (sz < sizeof (EFI_FILE_INFO))) {
        break;
      }

      Fi = (EFI_FILE_INFO *)Buf;
      if (((Fi->Attribute & EFI_FILE_DIRECTORY) != 0) || !SuiIsJpegName (Fi->FileName)) {
        continue;
      }

      if (S->WallCount < SUI_MAX_WALLS) {
        StrCpyS (S->WallNames[S->WallCount], 64, Fi->FileName);
        S->WallCount++;
      }
    }

    Dir->Close (Dir);
  }

  Root->Close (Root);

  /* sort names */
  for (i = 0; i < S->WallCount; i++) {
    for (j = i + 1; j < S->WallCount; j++) {
      if (StrCmp (S->WallNames[i], S->WallNames[j]) > 0) {
        CHAR16  tmp[64];
        StrCpyS (tmp, 64, S->WallNames[i]);
        StrCpyS (S->WallNames[i], 64, S->WallNames[j]);
        StrCpyS (S->WallNames[j], 64, tmp);
      }
    }
  }
}

static VOID
SuiBuildBackground (
  IN OUT SUI  *S
  )
{
  UINT32  x;
  UINT32  y;
  UINT32  sx;
  UINT32  sy;
  UINT8   *src;
  UINT8   r;
  UINT8   g;
  UINT8   b;
  INTN    dark;

  if ((S->Bg == NULL) || (S->WallRgb == NULL) || (S->WallW == 0) || (S->WallH == 0)) {
    return;
  }

  for (y = 0; y < S->H; y++) {
    sy = (UINT32)(((UINT64)y * S->WallH) / S->H);
    if (sy >= S->WallH) {
      sy = S->WallH - 1;
    }

    /* darken top & bottom for UI legibility */
    if (y < S->H / 3) {
      dark = 178 + (INTN)((y * 40) / (S->H / 3));
    } else if (y > (S->H * 2) / 3) {
      dark = 218 - (INTN)(((y - (S->H * 2) / 3) * 70) / (S->H / 3));
    } else {
      dark = 218;
    }

    if (dark < 140) {
      dark = 140;
    }

    if (dark > 240) {
      dark = 240;
    }

    for (x = 0; x < S->W; x++) {
      EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *p;
      sx = (UINT32)(((UINT64)x * S->WallW) / S->W);
      if (sx >= S->WallW) {
        sx = S->WallW - 1;
      }

      src = S->WallRgb + ((UINTN)sy * S->WallW + sx) * 3;
      r   = (UINT8)((src[0] * dark) / 255);
      g   = (UINT8)((src[1] * dark) / 255);
      b   = (UINT8)((src[2] * dark) / 255);
      p   = &S->Bg[(UINTN)y * S->W + x];
      p->Red      = r;
      p->Green    = g;
      p->Blue     = b;
      p->Reserved = 255;
    }
  }
}

static BOOLEAN
SuiLoadWallpaper (
  IN OUT SUI  *S,
  IN INTN     Index
  )
{
  CHAR16  Path[160];
  VOID    *File;
  UINTN   FileSize;
  UINT8   *Rgb;
  UINT32  W;
  UINT32  H;

  File     = NULL;
  FileSize = 0;
  if ((S->WallCount == 0) || (Index < 0) || (Index >= (INTN)S->WallCount)) {
    return FALSE;
  }

  UnicodeSPrint (Path, sizeof (Path), L"\\EFI\\sheng\\bootui\\wallpapers\\%s", S->WallNames[Index]);
  if (EFI_ERROR (UniXNUReadFile (S->Volume, Path, &File, &FileSize)) || (File == NULL)) {
    return FALSE;
  }

  if (!SuiDecodeJpeg ((UINT8 *)File, FileSize, &Rgb, &W, &H)) {
    FreePool (File);
    return FALSE;
  }

  FreePool (File);
  if (S->WallRgb != NULL) {
    FreePool (S->WallRgb);
  }

  S->WallRgb   = Rgb;
  S->WallW     = W;
  S->WallH     = H;
  S->WallIndex = Index;
  SuiBuildBackground (S);
  return TRUE;
}

/* ------------------------------------------------------------------------- */
/* persistence                                                               */
/* ------------------------------------------------------------------------- */

static VOID
SuiLoadConfig (
  IN OUT SUI  *S
  )
{
  UINTN  Size;
  SUI_PERSIST  Tmp;

  Size = sizeof (Tmp);
  if (!EFI_ERROR (gRT->GetVariable (L"ShengBootUi", &gSuiVarGuid, NULL, &Size, &Tmp)) &&
      (Size == sizeof (Tmp)) && (Tmp.Magic == SUI_CFG_MAGIC) && (Tmp.Ver == SUI_CFG_VER))
  {
    S->Cfg = Tmp;
    S->Cfg.DefaultAndroid = S->Cfg.DefaultAndroid ? 1 : 0;
    S->Cfg.DynamicBg      = S->Cfg.DynamicBg ? 1 : 0;
    if (S->Cfg.WallIndex >= SUI_MAX_WALLS) {
      S->Cfg.WallIndex = 0;
    }
  } else {
    ZeroMem (&S->Cfg, sizeof (S->Cfg));
    S->Cfg.Magic          = SUI_CFG_MAGIC;
    S->Cfg.Ver            = SUI_CFG_VER;
    S->Cfg.DefaultAndroid = 0;
    S->Cfg.DynamicBg      = 1;
    S->Cfg.WallIndex      = 0;
  }

  S->Stg = S->Cfg;
}

static EFI_STATUS
SuiSaveConfig (
  IN SUI  *S
  )
{
  S->Cfg.Magic = SUI_CFG_MAGIC;
  S->Cfg.Ver   = SUI_CFG_VER;
  return gRT->SetVariable (
                L"ShengBootUi",
                &gSuiVarGuid,
                EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS,
                sizeof (S->Cfg),
                &S->Cfg
                );
}

/* ------------------------------------------------------------------------- */
/* drawing                                                                   */
/* ------------------------------------------------------------------------- */

static VOID
SuiToast (
  IN OUT SUI       *S,
  IN CONST CHAR16  *Text
  )
{
  StrCpyS (S->Toast, 96, Text);
  S->ToastTicks = 72; /* 3.6 s */
}

static VOID
SuiDrawTopBar (
  IN SUI  *S
  )
{
  /* brand: circle "S" + sheng + subtitle */
  LFillRound (S, 46, 32, 46, 46, 23, 12, 18, 38, 130);
  LBorderRound (S, 46, 32, 46, 46, 23, 2, 255, 255, 255, 190);
  DrawText (S, L"S", 69, 43, 32, 255, 255, 255, 240, 1);
  DrawText (S, L"sheng", 104, 30, 48, 255, 255, 255, 245, 0);
  DrawText (S, L"双系统引导", 106, 70, 24, 220, 228, 244, 190, 0);

  /* right buttons: settings (gear) and restart */
  LFillRound (S, 1418, 32, 46, 46, 23, 10, 14, 30, 120);
  LBorderRound (S, 1418, 32, 46, 46, 23, 2, 255, 255, 255, 70);
  DrawIcon (S, 1, 1429, 43, 24, 235);

  LFillRound (S, 1474, 32, 46, 46, 23, 10, 14, 30, 120);
  LBorderRound (S, 1474, 32, 46, 46, 23, 2, 255, 255, 255, 70);
  DrawIcon (S, 2, 1485, 43, 24, 235);
}

static VOID
SuiDrawCard (
  IN SUI   *S,
  IN INTN  Idx,
  IN BOOLEAN Focused,
  IN BOOLEAN IsDefault
  )
{
  INTN  x;
  INTN  y;
  INTN  w;
  INTN  h;
  INTN  cx;

  x = 452 + Idx * 324;
  y = 340;
  w = 296;
  h = 272;
  cx = x + w / 2;

  if (Focused) {
    LBorderRound (S, x - 3, y - 3, w + 6, h + 6, 27, 3, 255, 255, 255, 120);
  }

  LFillRound (S, x, y, w, h, 24, 12, 18, 42, Focused ? 178 : 138);
  LBorderRound (S, x, y, w, h, 24, 2, 255, 255, 255, Focused ? 235 : 62);

  /* default pill */
  if (IsDefault) {
    LFillRound (S, x + 14, y + 14, 54, 22, 11, 250, 250, 252, 235);
    DrawText (S, L"默认", x + 41, y + 18, 20, 20, 24, 38, 255, 1);
  }

  /* check / ring top-right */
  if (Focused) {
    DrawIcon (S, 3, x + w - 46, y + 12, 34, 255);
  } else {
    LBorderRound (S, x + w - 44, y + 14, 30, 30, 15, 2, 255, 255, 255, 150);
  }

  /* icon */
  DrawIcon (S, Idx == 0 ? 5 : 4, cx - 38, y + 50, 76, 255);

  /* texts */
  if (Idx == 0) {
    DrawText (S, L"macOS 27.3", cx, y + 146, 64, 255, 255, 255, 245, 1);
    DrawText (S, L"ARM64 桌面系统", cx, y + 190, 32, 228, 234, 248, 220, 1);
    DrawText (S, L"分区系统 · Data 180 GB", cx, y + 228, 24, 200, 210, 230, 190, 1);
  } else {
    DrawText (S, L"HyperOS", cx, y + 146, 64, 255, 255, 255, 245, 1);
    DrawText (S, L"Android 系统", cx, y + 190, 32, 228, 234, 248, 220, 1);
    DrawText (S, L"原厂系统 · 线刷 / OTA", cx, y + 228, 24, 200, 210, 230, 190, 1);
  }
}

static VOID
SuiDrawBar (
  IN SUI   *S,
  IN INTN  Focus
  )
{
  static CONST CHAR16  *Labels[3] = { L"切换默认系统", L"Fastboot 线刷", L"关机" };
  static CONST UINT32  Icons[3]   = { 6, 7, 8 };
  INTN                 i;
  INTN                 x0;
  INTN                 iw;
  INTN                 cx;
  INTN                 tw;

  LFillRound (S, 452, 716, 620, 56, 28, 8, 12, 26, 150);
  LBorderRound (S, 452, 716, 620, 56, 28, 2, 255, 255, 255, 50);

  iw = 620 / 3;
  for (i = 0; i < 3; i++) {
    BOOLEAN  sel = (Focus == 2 + i);
    x0 = 452 + i * iw;
    cx = x0 + iw / 2;
    if (sel) {
      LFillRound (S, x0 + 5, 721, iw - 10, 46, 23, 255, 255, 255, 34);
      LBorderRound (S, x0 + 5, 721, iw - 10, 46, 23, 2, 255, 255, 255, 120);
    }

    tw = TextWidth (S, Labels[i], 28);
    DrawIcon (S, Icons[i], cx - tw / 2 - 24, 733, 22, sel ? 255 : 220);
    DrawText (S, Labels[i], cx - tw / 2 + 4, 734, 28, 255, 255, 255, sel ? 255 : 220, 0);
  }
}

static UINT8
GlowSample (
  IN SUI    *S,
  IN INTN   gx16,
  IN INTN   gy16
  )
{
  INTN  x0;
  INTN  y0;
  INTN  fx;
  INTN  fy;
  INTN  a00;
  INTN  a10;
  INTN  a01;
  INTN  a11;
  INTN  top;
  INTN  bot;

  if ((gx16 <= 0) || (gy16 <= 0) || (gx16 >= (127 << 16)) || (gy16 >= (127 << 16))) {
    return 0;
  }

  x0 = gx16 >> 16;
  y0 = gy16 >> 16;
  fx = gx16 & 0xffff;
  fy = gy16 & 0xffff;
  if ((x0 < 0) || (y0 < 0) || (x0 >= 127) || (y0 >= 127)) {
    return 0;
  }

  a00 = S->Glow[(UINTN)y0 * 128 + x0];
  a10 = S->Glow[(UINTN)y0 * 128 + x0 + 1];
  a01 = S->Glow[(UINTN)(y0 + 1) * 128 + x0];
  a11 = S->Glow[(UINTN)(y0 + 1) * 128 + x0 + 1];
  top = a00 + ((a10 - a00) * fx) / 65536;
  bot = a01 + ((a11 - a01) * fx) / 65536;
  return (UINT8)(top + ((bot - top) * fy) / 65536);
}

static VOID
SuiDrawGlow (
  IN SUI  *S
  )
{
  INTN   phase;
  INTN   amp;
  INTN   ix;
  INTN   iy;
  INTN   a;
  INTN   dcx;
  INTN   dcy;
  INTN   drx;
  INTN   dry;

  if ((S->Glow == NULL) || !S->Cfg.DynamicBg) {
    return;
  }

  phase = S->AnimStep % 240;
  amp   = phase < 120 ? phase : 240 - phase;
  amp   = (amp * 255) / 120;

  dcx = Sx (S, 762) + (Sx (S, 30) * ((S->AnimStep / 3) % 20 - 10)) / 10;
  dcy = Sy (S, 430);
  drx = Sx (S, 560);
  dry = Sy (S, 330);
  for (iy = -dry; iy <= dry; iy++) {
    for (ix = -drx; ix <= drx; ix++) {
      INTN  gx16 = ((ix + drx) * 127 * 65536) / (2 * drx);
      INTN  gy16 = ((iy + dry) * 127 * 65536) / (2 * dry);
      a = GlowSample (S, gx16, gy16);
      if (a != 0) {
        AddPx (S, dcx + ix, dcy + iy, 86, 120, 255, (UINT32)(a * (amp + 40)) / (255 * 3));
      }
    }
  }

  dcx = Sx (S, 500) + (Sx (S, 40) * ((S->AnimStep / 4) % 20 - 10)) / 10;
  dcy = Sy (S, 900);
  drx = Sx (S, 380);
  dry = Sy (S, 160);
  for (iy = -dry; iy <= dry; iy++) {
    for (ix = -drx; ix <= drx; ix++) {
      INTN  gx16 = ((ix + drx) * 127 * 65536) / (2 * drx);
      INTN  gy16 = ((iy + dry) * 127 * 65536) / (2 * dry);
      a = GlowSample (S, gx16, gy16);
      if (a != 0) {
        AddPx (S, dcx + ix, dcy + iy, 255, 140, 70, (UINT32)(a * (295 - amp)) / (255 * 4));
      }
    }
  }
}

static CONST CHAR16 *
SuiDefaultName (
  IN SUI  *S
  )
{
  return S->Cfg.DefaultAndroid ? L"HyperOS" : L"macOS 27.3";
}

static VOID
SuiRenderMain (
  IN SUI  *S
  )
{
  CHAR16  Line[128];
  INTN    sec;
  INTN    x;
  INTN    y;
  INTN    editorial;

  CopyMem (S->Back, S->Bg, (UINTN)S->W * S->H * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  if (S->Cfg.DynamicBg) {
    SuiDrawGlow (S);
  }

  SuiDrawTopBar (S);

  /* heading */
  DrawText (S, L"选择启动系统", 762, 116, 112, 255, 255, 255, 250, 1);
  DrawText (S, L"小米平板 6S Pro · 12 GB 内存 · SM8550", 762, 198, 28, 226, 232, 248, 225, 1);

  /* cards */
  SuiDrawCard (S, 0, S->Focus == 0, S->Cfg.DefaultAndroid == 0);
  SuiDrawCard (S, 1, S->Focus == 1, S->Cfg.DefaultAndroid == 1);

  /* hints */
  DrawText (S, L"音量键切换系统，按电源键启动 · 也可按 1 / 2 直接启动", 762, 628, 24, 240, 244, 255, 225, 1);

  if (S->Countdown && (S->CountdownMs > 0)) {
    sec = (S->CountdownMs + 999) / 1000;
    UnicodeSPrint (Line, sizeof (Line), L"%d 秒后自动启动 %s", (INT32)sec, SuiDefaultName (S));
    DrawText (S, Line, 762, 658, 28, 180, 214, 255, 240, 1);
  } else {
    DrawText (S, L"已停止倒计时，请选择", 762, 658, 28, 180, 214, 255, 235, 1);
  }

  DrawText (S, L"右上角设置可更换壁纸 / 开关动态背景", 762, 692, 24, 220, 228, 244, 190, 1);

  SuiDrawBar (S, S->Focus);

  DrawText (S, L"音量 +/- 切换 · 电源键启动 · 1 / 2 选择 · D 设为默认", 762, 916, 24, 230, 236, 250, 200, 1);

  if (S->Toast[0] != 0) {
    INTN  tw = TextWidth (S, S->Toast, 28);
    LFillRound (S, 762 - tw / 2 - 26, 846, tw + 52, 42, 21, 6, 10, 22, 190);
    LBorderRound (S, 762 - tw / 2 - 26, 846, tw + 52, 42, 21, 2, 255, 255, 255, 70);
    DrawText (S, S->Toast, 762, 853, 28, 255, 255, 255, 240, 1);
  }
  (void)x;
  (void)y;
  (void)editorial;
}

static VOID
SuiDrawSettingRow (
  IN SUI        *S,
  IN INTN       Index,
  IN CONST CHAR16 *Title,
  IN CONST CHAR16 *Desc
  )
{
  INTN  y;
  INTN  px;
  INTN  py;
  INTN  pw;

  y = 276 + Index * 74;
  px = 420;
  py = y;
  pw = 684;
  if (S->SetFocus == Index) {
    LFillRound (S, px - 14, py - 8, pw + 28, 64, 14, 255, 255, 255, 18);
  }

  DrawText (S, Title, px, y, 32, 255, 255, 255, 245, 0);
  DrawText (S, Desc, px, y + 34, 24, 214, 222, 240, 185, 0);
}

static VOID
SuiRenderSettings (
  IN SUI  *S
  )
{
  CHAR16  Line[128];
  INTN    tw;
  INTN    px;
  INTN    py;
  INTN    pw;
  INTN    ph;
  INTN    ty;
  INTN    thumbY;
  INTN    sepY;

  CopyMem (S->Back, S->Bg, (UINTN)S->W * S->H * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  if (S->Cfg.DynamicBg) {
    SuiDrawGlow (S);
  }

  /* dim */
  FillRectDev (S, 0, 0, (INTN)S->W, (INTN)S->H, 4, 6, 14, 120);

  px = 372;
  py = 150;
  pw = 780;
  ph = 716;
  LFillRound (S, px, py, pw, ph, 26, 10, 14, 32, 200);
  LBorderRound (S, px, py, pw, ph, 26, 2, 255, 255, 255, 90);

  DrawText (S, L"设置", px + 48, py + 24, 64, 255, 255, 255, 250, 0);
  DrawText (S, L"个性化你的启动界面", px + 50, py + 80, 24, 220, 228, 244, 190, 0);

  sepY = py + 110;
  FillRectDev (S, Sx (S, px + 48), Sy (S, sepY), Sx (S, px + pw - 48) - Sx (S, px + 48),
               Sy (S, sepY + 1) - Sy (S, sepY) > 0 ? Sy (S, sepY + 1) - Sy (S, sepY) : 1,
               255, 255, 255, 45);

  ty = py + 126;

  /* row 0: default system */
  SuiDrawSettingRow (S, 0, L"默认系统", L"启动界面默认高亮的系统（不自动启动）");
  LFillRound (S, px + pw - 48 - 150, ty + 2, 150, 34, 17, 18, 24, 46, 200);
  LBorderRound (S, px + pw - 48 - 150, ty + 2, 150, 34, 17, 2, 255, 255, 255, S->SetFocus == 0 ? 235 : 120);
  DrawText (S, S->Stg.DefaultAndroid ? L"HyperOS" : L"macOS 27.3", px + pw - 48 - 75, ty + 8, 28, 255, 255, 255, 240, 1);

  /* row 1: dynamic background */
  SuiDrawSettingRow (S, 1, L"动态背景", L"光晕缓动（关闭后保持静态壁纸）");
  DrawText (S, S->Stg.DynamicBg ? L"已开启" : L"已关闭", px + pw - 48 - 86, ty + 74 + 6, 24, 234, 240, 252, 220, 2);
  {
    INTN  sx0 = px + pw - 48 - 72;
    INTN  sy0 = ty + 74 + 2;
    LFillRound (S, sx0, sy0, 72, 36, 18, S->Stg.DynamicBg ? 40 : 60, S->Stg.DynamicBg ? 170 : 70, S->Stg.DynamicBg ? 255 : 90, 235);
    if (S->SetFocus == 1) {
      LBorderRound (S, sx0 - 2, sy0 - 2, 76, 40, 20, 2, 255, 255, 255, 210);
    }

    LFillRound (S, S->Stg.DynamicBg ? sx0 + 38 : sx0 + 2, sy0 + 2, 32, 32, 16, 255, 255, 255, 250);
  }

  /* row 2: wallpaper */
  SuiDrawSettingRow (S, 2, L"更换壁纸", L"点按预览循环切换当前壁纸");
  thumbY = ty + 148 + 20;
  {
    INTN  tx  = px + 48;
    INTN  twd = 170;
    INTN  thd = 112;
    INTN  dw  = Sx (S, tx + twd) - Sx (S, tx);
    INTN  dh  = Sy (S, thumbY + thd) - Sy (S, thumbY);
    INTN  ix;
    INTN  iy;

    LFillRound (S, tx - 3, thumbY - 3, twd + 6, thd + 6, 12, 255, 255, 255, S->SetFocus == 2 ? 200 : 70);
    if ((S->WallRgb != NULL) && (dw > 0) && (dh > 0)) {
      for (iy = 0; iy < dh; iy++) {
        for (ix = 0; ix < dw; ix++) {
          UINT32  sx2 = (UINT32)(((UINT64)ix * S->WallW) / (UINT32)dw);
          UINT32  sy2 = (UINT32)(((UINT64)iy * S->WallH) / (UINT32)dh);
          UINT8   *sp;
          INTN    ddx;
          INTN    ddy;
          if (sx2 >= S->WallW) {
            sx2 = S->WallW - 1;
          }

          if (sy2 >= S->WallH) {
            sy2 = S->WallH - 1;
          }

          sp  = S->WallRgb + ((UINTN)sy2 * S->WallW + sx2) * 3;
          ddx = Sx (S, tx) + ix;
          ddy = Sy (S, thumbY) + iy;
          if ((ddx >= 0) && (ddy >= 0) && (ddx < (INTN)S->W) && (ddy < (INTN)S->H)) {
            EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *dp = &S->Back[(UINTN)ddy * S->W + (UINTN)ddx];
            dp->Red   = sp[0];
            dp->Green = sp[1];
            dp->Blue  = sp[2];
          }
        }
      }
    }

    {
      INTN  rx = px + 48;
      INTN  ry = thumbY + thd + 20;
      INTN  rw = 190;
      INTN  rh = 36;
      LFillRound (S, rx, ry, rw, rh, 18, 12, 18, 40, 170);
      LBorderRound (S, rx, ry, rw, rh, 18, 2, 255, 255, 255, S->SetFocus == 3 ? 230 : 110);
      DrawText (S, L"C 恢复默认设置", rx + rw / 2, ry + 6, 24, 255, 255, 255, 235, 1);
    }

    {
      INTN  ix = px + 248;
      CONST CHAR16  *name;
      if ((S->Stg.WallIndex == 0) || (S->Stg.WallIndex >= S->WallCount)) {
        name = L"内置壁纸 · 星夜悬崖";
      } else {
        name = S->WallNames[S->Stg.WallIndex];
      }

      DrawText (S, name, ix, thumbY - 6, 44, 255, 255, 255, 245, 0);
      DrawText (S, L"ESP 壁纸放在 \\EFI\\sheng\\bootui\\wallpapers\\", ix, thumbY + 50, 24, 226, 232, 248, 205, 0);
      DrawText (S, L"建议 JPG 1524×1016 · 可放多张轮换", ix, thumbY + 80, 24, 226, 232, 248, 185, 0);
      UnicodeSPrint (Line, sizeof (Line), L"%d / %d", (INT32)(S->Stg.WallIndex + 1), (INT32)S->WallCount);
      DrawText (S, Line, ix, thumbY + 110, 28, 255, 255, 255, 230, 0);
    }
  }

  DrawText (S, L"默认系统、壁纸与动态开关写入 UEFI NVRAM，重启后保留", px + pw / 2, py + 512, 24, 214, 222, 240, 185, 1);

  {
    INTN  bx;
    INTN  by;
    INTN  bw;
    INTN  bh;
    bx = px + 48;
    by = py + ph - 60;
    bw = 110;
    bh = 38;
    LFillRound (S, bx, by, bw, bh, 19, 12, 18, 40, 180);
    LBorderRound (S, bx, by, bw, bh, 19, 2, 255, 255, 255, S->SetFocus == 4 ? 235 : 120);
    DrawText (S, L"返回", bx + bw / 2, by + 7, 28, 255, 255, 255, 235, 1);

    bx = px + pw - 48 - 150;
    LFillRound (S, bx, by, 150, bh, 19, 248, 250, 255, 245);
    if (S->SetFocus == 5) {
      LBorderRound (S, bx - 3, by - 3, 156, bh + 6, 22, 3, 160, 200, 255, 230);
    }

    DrawText (S, L"保存并返回", bx + 75, by + 7, 28, 20, 24, 40, 255, 1);
  }

  (void)tw;
  DrawText (S, L"音量 +/- 切换 · 电源键确认 · 左右调整", px + pw / 2, py + ph + 14, 24, 230, 236, 250, 190, 1);

  if (S->Toast[0] != 0) {
    INTN  tw2 = TextWidth (S, S->Toast, 28);
    LFillRound (S, px + pw / 2 - tw2 / 2 - 26, py + ph - 138, tw2 + 52, 42, 21, 6, 10, 22, 200);
    LBorderRound (S, px + pw / 2 - tw2 / 2 - 26, py + ph - 138, tw2 + 52, 42, 21, 2, 255, 255, 255, 80);
    DrawText (S, S->Toast, px + pw / 2, py + ph - 131, 28, 255, 255, 255, 240, 1);
  }
}

static VOID
SuiRender (
  IN SUI  *S
  )
{
  if (S->Back == NULL) {
    return;
  }

  if (S->Screen == SUI_SCREEN_SETTINGS) {
    SuiRenderSettings (S);
  } else {
    SuiRenderMain (S);
  }

  S->Gop->Blt (S->Gop, S->Back, EfiBltBufferToVideo, 0, 0, 0, 0, S->W, S->H, 0);
  S->AnimStep++;
}

/* ------------------------------------------------------------------------- */
/* input                                                                     */
/* ------------------------------------------------------------------------- */

static VOID
SuiFindEntries (
  IN OUT SUI  *S
  )
{
  UINTN  i;
  UNIXNU_CONFIG  *C;

  C = S->Config;
  S->MacIdx   = -1;
  S->HyperIdx = -1;
  S->FastIdx  = -1;
  S->ShutIdx  = -1;
  S->ResetIdx = -1;
  for (i = 0; i < C->EntryCount; i++) {
    UNIXNU_ENTRY  *e = &C->Entries[i];
    if ((e->Type == UniXNUEntryXnu) && (S->MacIdx < 0)) {
      S->MacIdx = (INTN)i;
    } else if (e->Type == UniXNUEntryAction) {
      if ((e->Action == UniXNUActionAndroid) && (S->HyperIdx < 0)) {
        S->HyperIdx = (INTN)i;
      } else if ((e->Action == UniXNUActionFastboot) && (S->FastIdx < 0)) {
        S->FastIdx = (INTN)i;
      } else if ((e->Action == UniXNUActionShutdown) && (S->ShutIdx < 0)) {
        S->ShutIdx = (INTN)i;
      } else if ((e->Action == UniXNUActionReset) && (S->ResetIdx < 0)) {
        S->ResetIdx = (INTN)i;
      }
    }
  }
}

static INTN
SuiDefaultCard (
  IN SUI  *S
  )
{
  return S->Cfg.DefaultAndroid ? 1 : 0;
}

static VOID
SuiSetWallpaper (
  IN OUT SUI  *S,
  IN INTN     Index
  )
{
  if (S->WallCount == 0) {
    return;
  }

  if (Index < 0) {
    Index = (INTN)S->WallCount - 1;
  }

  if (Index >= (INTN)S->WallCount) {
    Index = 0;
  }

  if (!SuiLoadWallpaper (S, Index)) {
    SuiToast (S, L"未找到壁纸");
  }
}

/* returns entry index to boot, or -1 to keep running */
static INTN
SuiHandleMainKey (
  IN OUT SUI   *S,
  IN EFI_INPUT_KEY Key,
  IN BOOLEAN   *Redraw
  )
{
  UINT16  sc = Key.ScanCode;
  CHAR16  ch = Key.UnicodeChar;

  if ((sc == SCAN_UP) || (ch == L'k')) {
    S->Focus = (S->Focus == 0) ? 6 : S->Focus - 1;
    *Redraw  = TRUE;
    return -1;
  }

  if ((sc == SCAN_DOWN) || (ch == L'j')) {
    S->Focus = (S->Focus + 1) % 7;
    *Redraw  = TRUE;
    return -1;
  }

  if (sc == SCAN_LEFT) {
    if (S->Focus <= 1) {
      S->Focus = 1 - S->Focus;
    } else if ((S->Focus >= 2) && (S->Focus <= 4)) {
      S->Focus = (S->Focus == 2) ? 4 : S->Focus - 1;
    } else {
      S->Focus = (S->Focus == 5) ? 6 : 5;
    }

    *Redraw = TRUE;
    return -1;
  }

  if ((ch == L'1') || (ch == L'2')) {
    INTN  idx = (ch == L'1') ? 0 : 1;
    if ((idx == 0) && (S->MacIdx >= 0)) {
      return S->MacIdx;
    }

    if ((idx == 1) && (S->HyperIdx >= 0)) {
      return S->HyperIdx;
    }

    return -1;
  }

  if ((ch == L'd') || (ch == L'D')) {
    if (S->Focus <= 1) {
      S->Cfg.DefaultAndroid = (UINT8)S->Focus;
    } else {
      S->Cfg.DefaultAndroid = S->Cfg.DefaultAndroid ? 0 : 1;
    }

    SuiSaveConfig (S);
    SuiToast (S, S->Cfg.DefaultAndroid ? L"已切换默认系统：HyperOS" : L"已切换默认系统：macOS 27.3");
    *Redraw = TRUE;
    return -1;
  }

  if ((ch == L's') || (ch == L'S')) {
    S->Stg.Magic          = SUI_CFG_MAGIC;
    S->Stg.Ver            = SUI_CFG_VER;
    S->Stg.DefaultAndroid = S->Cfg.DefaultAndroid;
    S->Stg.DynamicBg      = S->Cfg.DynamicBg;
    S->Stg.WallIndex      = S->Cfg.WallIndex;
    S->Screen             = SUI_SCREEN_SETTINGS;
    S->SetFocus           = 0;
    *Redraw               = TRUE;
    return -1;
  }

  /* confirm */
  if ((ch == CHAR_CARRIAGE_RETURN) || (ch == CHAR_LINEFEED) || (ch == L' ') ||
      (sc == SCAN_RIGHT) || (sc == SCAN_SUSPEND))
  {
    switch (S->Focus) {
      case 0:
        if (S->MacIdx >= 0) {
          return S->MacIdx;
        }

        break;
      case 1:
        if (S->HyperIdx >= 0) {
          return S->HyperIdx;
        }

        break;
      case 2:
        S->Cfg.DefaultAndroid = S->Cfg.DefaultAndroid ? 0 : 1;
        SuiSaveConfig (S);
        SuiToast (S, S->Cfg.DefaultAndroid ? L"已切换默认系统：HyperOS" : L"已切换默认系统：macOS 27.3");
        break;
      case 3:
        if (S->FastIdx >= 0) {
          return S->FastIdx;
        }

        break;
      case 4:
        if (S->ShutIdx >= 0) {
          return S->ShutIdx;
        }

        break;
      case 5:
        S->Stg.Magic          = SUI_CFG_MAGIC;
        S->Stg.Ver            = SUI_CFG_VER;
        S->Stg.DefaultAndroid = S->Cfg.DefaultAndroid;
        S->Stg.DynamicBg      = S->Cfg.DynamicBg;
        S->Stg.WallIndex      = S->Cfg.WallIndex;
        S->Screen             = SUI_SCREEN_SETTINGS;
        S->SetFocus           = 0;
        break;
      case 6:
        if (S->ResetIdx >= 0) {
          return S->ResetIdx;
        }

        if (S->ShutIdx >= 0) {
          return S->ShutIdx;
        }

        break;
      default:
        break;
    }

    *Redraw = TRUE;
  }

  return -1;
}

static INTN
SuiHandleSettingsKey (
  IN OUT SUI   *S,
  IN EFI_INPUT_KEY Key,
  IN BOOLEAN   *Redraw
  )
{
  UINT16  sc = Key.ScanCode;
  CHAR16  ch = Key.UnicodeChar;

  if ((sc == SCAN_UP) || (ch == L'k')) {
    S->SetFocus = (S->SetFocus == 0) ? 5 : S->SetFocus - 1;
    *Redraw     = TRUE;
    return -1;
  }

  if ((sc == SCAN_DOWN) || (ch == L'j')) {
    S->SetFocus = (S->SetFocus + 1) % 6;
    *Redraw     = TRUE;
    return -1;
  }

  if ((ch == L'c') || (ch == L'C')) {
    S->Stg.DefaultAndroid = 0;
    S->Stg.DynamicBg      = 1;
    S->Stg.WallIndex      = 0;
    SuiSetWallpaper (S, 0);
    SuiToast (S, L"已恢复默认设置");
    *Redraw = TRUE;
    return -1;
  }

  if (sc == SCAN_ESC) {
    /* discard staged changes */
    S->Stg = S->Cfg;
    if (S->Stg.WallIndex != S->WallIndex) {
      SuiLoadWallpaper (S, S->Stg.WallIndex);
    }

    S->Screen = SUI_SCREEN_MAIN;
    *Redraw   = TRUE;
    return -1;
  }

  if ((sc == SCAN_LEFT) || (sc == SCAN_RIGHT)) {
    INTN  dir = (sc == SCAN_RIGHT) ? 1 : -1;
    if (S->SetFocus == 0) {
      S->Stg.DefaultAndroid = S->Stg.DefaultAndroid ? 0 : 1;
    } else if (S->SetFocus == 1) {
      S->Stg.DynamicBg = S->Stg.DynamicBg ? 0 : 1;
    } else if (S->SetFocus == 2) {
      SuiSetWallpaper (S, (INTN)S->Stg.WallIndex + dir);
      S->Stg.WallIndex = (UINT8)S->WallIndex;
    }

    *Redraw = TRUE;
    return -1;
  }

  if ((ch == CHAR_CARRIAGE_RETURN) || (ch == CHAR_LINEFEED) || (ch == L' ') ||
      (sc == SCAN_SUSPEND))
  {
    switch (S->SetFocus) {
      case 0:
        S->Stg.DefaultAndroid = S->Stg.DefaultAndroid ? 0 : 1;
        break;
      case 1:
        S->Stg.DynamicBg = S->Stg.DynamicBg ? 0 : 1;
        break;
      case 2:
        SuiSetWallpaper (S, (INTN)S->Stg.WallIndex + 1);
        S->Stg.WallIndex = (UINT8)S->WallIndex;
        break;
      case 3:
        S->Stg.DefaultAndroid = 0;
        S->Stg.DynamicBg      = 1;
        S->Stg.WallIndex      = 0;
        SuiSetWallpaper (S, 0);
        SuiToast (S, L"已恢复默认设置");
        break;
      case 4:
        S->Stg = S->Cfg;
        if (S->Stg.WallIndex != S->WallIndex) {
          SuiLoadWallpaper (S, S->Stg.WallIndex);
        }

        S->Screen = SUI_SCREEN_MAIN;
        break;
      case 5:
        S->Stg.WallIndex = (UINT8)S->WallIndex;
        S->Cfg           = S->Stg;
        SuiSaveConfig (S);
        S->Screen = SUI_SCREEN_MAIN;
        SuiToast (S, L"设置已保存");
        break;
      default:
        break;
    }

    *Redraw = TRUE;
  }

  return -1;
}

/* ------------------------------------------------------------------------- */
/* entry                                                                     */
/* ------------------------------------------------------------------------- */

static BOOLEAN
SuiInitGraphics (
  IN OUT SUI             *S,
  IN     UNIXNU_UI       *Ui,
  IN     UNIXNU_CONFIG   *Config
  )
{
  UINTN  i;
  UINTN  j;

  ZeroMem (S, sizeof (*S));
  S->Gop    = Ui->Gop;
  S->W      = Ui->Width;
  S->H      = Ui->Height;
  S->Config = Config;
  if ((S->Gop == NULL) || (S->W < 640) || (S->H < 480) || (S->W > 8192) || (S->H > 8192)) {
    UnicodeSPrint (S->Fail, sizeof (S->Fail), L"no graphics %ux%u", S->W, S->H);
    return FALSE;
  }

  if (!SuiLoadAssets (S)) {
    UnicodeSPrint (S->Fail, sizeof (S->Fail), L"assets missing (%ux%u)", S->W, S->H);
    return FALSE;
  }

  S->Back = AllocatePool ((UINTN)S->W * S->H * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  S->Bg   = AllocatePool ((UINTN)S->W * S->H * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  S->Glow = AllocatePool (128 * 128);
  if ((S->Back == NULL) || (S->Bg == NULL) || (S->Glow == NULL)) {
    UnicodeSPrint (S->Fail, sizeof (S->Fail), L"alloc fail %ux%u", S->W, S->H);
    return FALSE;
  }

  for (i = 0; i < 128; i++) {
    for (j = 0; j < 128; j++) {
      INTN  dx = (INTN)i - 64;
      INTN  dy = (INTN)j - 64;
      INTN  d2 = dx * dx + dy * dy;
      INTN  a  = 0;
      if (d2 < 64 * 64) {
        /* (1 - d2/r2)^2 */
        INTN  t = 64 * 64 - d2;
        a = (t * t) / (64 * 64);
        a = (a * 255) / (64 * 64);
        if (a > 255) {
          a = 255;
        }
      }

      S->Glow[i * 128 + j] = (UINT8)a;
    }
  }

  /* default fallback background */
  for (i = 0; i < (UINTN)S->W * S->H; i++) {
    S->Bg[i].Red      = 12;
    S->Bg[i].Green    = 20;
    S->Bg[i].Blue     = 46;
    S->Bg[i].Reserved = 255;
  }

  SuiScanWallpapers (S);
  SuiLoadConfig (S);
  if (S->Cfg.WallIndex >= S->WallCount) {
    S->Cfg.WallIndex = 0;
    S->Stg.WallIndex = 0;
  }

  if (!SuiLoadWallpaper (S, S->Cfg.WallIndex)) {
    SuiLoadWallpaper (S, 0);
  }

  SuiFindEntries (S);
  S->Screen  = SUI_SCREEN_MAIN;
  S->Focus   = SuiDefaultCard (S);
  S->SetFocus = 0;
  return TRUE;
}

UINTN
UniXNUShengMenuRun (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN BOOLEAN        Countdown
  )
{
  SUI           *S;
  EFI_STATUS    Status;
  EFI_EVENT     Timer;
  EFI_EVENT     Events[2];
  UINTN         EventCount;
  UINTN         Sig;
  EFI_INPUT_KEY Key;
  INTN          Result;
  BOOLEAN       Redraw;
  BOOLEAN       HasInput;
  INTN          LastSec;
  UINTN         FrameTick;
  INTN          DefaultIdx;

  S = AllocateZeroPool (sizeof (SUI));
  if (S == NULL) {
    Ui->Theme = UniXNUThemeDefault;
    return UniXNUMenuRun (Ui, Config, Countdown);
  }

  if (!SuiInitGraphics (S, Ui, Config)) {
    UnicodeSPrint (Ui->Notice, sizeof (Ui->Notice), L"UI: %s", S->Fail[0] ? S->Fail : L"init failed");
    FreePool (S);
    Ui->Theme = UniXNUThemeDefault;
    return UniXNUMenuRun (Ui, Config, Countdown);
  }

  HasInput = (gST->ConIn != NULL) && (gST->ConIn->WaitForKey != NULL);
  S->Countdown = Countdown && (Config->Timeout >= 0);
  S->CountdownMs = (INTN)Config->Timeout * 1000;
  if (!Countdown && (Config->Timeout < 0)) {
    S->Countdown = FALSE;
  }

  S->AnimStep = 0;
  Redraw      = TRUE;
  LastSec     = -1;
  FrameTick   = 0;
  DefaultIdx  = SuiDefaultCard (S);

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  if (EFI_ERROR (Status)) {
    return (UINTN)(DefaultIdx == 0 && S->MacIdx >= 0 ? S->MacIdx : S->HyperIdx >= 0 ? S->HyperIdx : 0);
  }

  gBS->SetTimer (Timer, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (SUI_TICK_MS));
  EventCount    = 0;
  Events[EventCount++] = Timer;
  if (HasInput) {
    Events[EventCount++] = gST->ConIn->WaitForKey;
  }

  Result = -1;
  for (;;) {
    if (Redraw) {
      SuiRender (S);
      Redraw = FALSE;
    }

    Status = gBS->WaitForEvent (EventCount, Events, &Sig);
    if (EFI_ERROR (Status)) {
      break;
    }

    if (Sig == 0) {
      FrameTick++;
      if (S->ToastTicks > 0) {
        S->ToastTicks--;
        if (S->ToastTicks == 0) {
          S->Toast[0] = 0;
          Redraw     = TRUE;
        }
      }

      if (S->Countdown && (S->CountdownMs > 0)) {
        INTN  sec;
        S->CountdownMs -= SUI_TICK_MS;
        sec = (S->CountdownMs + 999) / 1000;
        if (sec != LastSec) {
          LastSec = sec;
          Redraw  = TRUE;
        }

        if (S->CountdownMs <= 0) {
          if (S->Screen == SUI_SCREEN_SETTINGS) {
            /* keep waiting in settings; do not auto-boot */
            S->Countdown = FALSE;
          } else {
            DefaultIdx = SuiDefaultCard (S);
            if ((DefaultIdx == 0) && (S->MacIdx >= 0)) {
              Result = S->MacIdx;
            } else if ((DefaultIdx == 1) && (S->HyperIdx >= 0)) {
              Result = S->HyperIdx;
            }

            break;
          }
        }
      }

      /* dynamic background animation: redraw about every 200 ms */
      if (S->Cfg.DynamicBg && ((FrameTick % 4) == 0) && (S->ToastTicks == 0 || (FrameTick % 4) == 0)) {
        Redraw = TRUE;
      }
    } else {
      if (EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
        continue;
      }

      if (S->Countdown) {
        S->Countdown = FALSE;
        if (Key.ScanCode == SCAN_NULL && Key.UnicodeChar == 0) {
          Redraw = TRUE;
          continue;
        }
      }

      if (S->Screen == SUI_SCREEN_SETTINGS) {
        Result = SuiHandleSettingsKey (S, Key, &Redraw);
      } else {
        Result = SuiHandleMainKey (S, Key, &Redraw);
      }

      if (Result >= 0) {
        break;
      }
    }
  }

  gBS->SetTimer (Timer, TimerCancel, 0);
  gBS->CloseEvent (Timer);

  /* clean up large buffers */
  if (S->Back != NULL) {
    FreePool (S->Back);
  }

  if (S->Bg != NULL) {
    FreePool (S->Bg);
  }

  if (S->WallRgb != NULL) {
    FreePool (S->WallRgb);
  }

  if (S->Glow != NULL) {
    FreePool (S->Glow);
  }

  if (S->Font != NULL) {
    FreePool (S->Font);
  }

  if (S->Icons != NULL) {
    FreePool (S->Icons);
  }

  FreePool (S);

  if (Result < 0) {
    Result = 0;
  }

  return (UINTN)Result;
}
