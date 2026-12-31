/** @file
  TB710FU 现代 UEFI 多系统菜单渲染引擎（3200x2000 抗锯齿自绘 UI）。

  特性：
    - 离屏 WRITE_BACK 缓冲 + 局部脏矩形 Blit，零闪烁、切换顺滑；
    - 深色微渐变背景 + 柔和中心环境光晕，支持单卡片无痕局部重绘；
    - 精确整数 SDF 圆角矩形、聚焦蓝光外发光、抗锯齿圆形品牌徽章与矢量图标；
    - 4bpp（16 级灰度）抗锯齿中英文字库（Small 30px / Body 48px / Title 68px）；
    - 2x3 现代玻璃卡片网格 + 顶部状态/电量/倒计时条 + 底部居中机型标识 + 磨砂遮罩弹窗。

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef TB710FU_HOST_PREVIEW
#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#endif

#include "Tb710fuFont.h"
#include "Tb710fuFontSdf.h"
#include "Tb710fuMenuUi.h"

//
// 卡片与界面配色（0x00RRGGBB）
//
#define COLOR_CARD_BG          0x001B1F27U
#define COLOR_CARD_BG_HOT      0x001E2836U
#define COLOR_CARD_BG_DIM      0x0015181FU
#define COLOR_CARD_BORDER      0x002D3542U
#define COLOR_CARD_BORDER_DIM  0x00222730U
#define COLOR_CARD_HILITE      0x0029303CU
#define COLOR_TAB_BG           0x00171B22U
#define COLOR_TAB_ACTIVE       0x00243144U
#define COLOR_MODAL_BG         0x001A202AU
#define COLOR_MODAL_BORDER     0x00364152U
#define COLOR_BTN_IDLE         0x00222A36U

//
// 3200x2000 基准布局常量（非 3200x2000 时按中心自适应偏移）
//
#define UI_CARD_W              850
#define UI_CARD_H              430
#define UI_CARD_GAP_X          60
#define UI_CARD_GAP_Y          54
#define UI_CARD_RADIUS         26
#define UI_GLOW_PAD            16

#define UI_TAB_TOTAL_W         472
#define UI_TAB_H               64
#define UI_TAB_Y               416
#define UI_GRID_TOP_Y          536

typedef enum {
  FONT_SMALL = 0,
  FONT_BODY,
  FONT_TITLE
} UI_FONT_KIND;

//
// ------------------------- 整数数学与颜色工具 -------------------------
//
STATIC
INT32
Abs32 (
  IN INT32  V
  )
{
  return (V < 0) ? -V : V;
}

STATIC
INT32
Clamp32 (
  IN INT32  V,
  IN INT32  Lo,
  IN INT32  Hi
  )
{
  if (V < Lo) {
    return Lo;
  }
  if (V > Hi) {
    return Hi;
  }
  return V;
}

STATIC
UINT32
ISqrt64 (
  IN UINT64  Val
  )
{
  UINT64  Res = 0;
  UINT64  Bit = 1ULL << 62;

  while (Bit > Val) {
    Bit >>= 2;
  }
  while (Bit != 0) {
    if (Val >= Res + Bit) {
      Val -= Res + Bit;
      Res  = (Res >> 1) + Bit;
    } else {
      Res >>= 1;
    }
    Bit >>= 2;
  }
  return (UINT32)Res;
}

STATIC
UINT32
PackColor (
  IN UINT32  R,
  IN UINT32  G,
  IN UINT32  B
  )
{
  return ((R & 0xFFU) << 16) | ((G & 0xFFU) << 8) | (B & 0xFFU);
}

STATIC
UINT32
BlendRgb (
  IN UINT32  Bg,
  IN UINT32  Fg,
  IN UINT32  Alpha
  )
{
  UINT32  Inv;
  UINT32  R;
  UINT32  G;
  UINT32  B;

  if (Alpha >= 255U) {
    return Fg;
  }
  if (Alpha == 0U) {
    return Bg;
  }

  Inv = 255U - Alpha;
  R   = (((Fg >> 16) & 0xFFU) * Alpha + ((Bg >> 16) & 0xFFU) * Inv + 127U) / 255U;
  G   = (((Fg >> 8) & 0xFFU) * Alpha + ((Bg >> 8) & 0xFFU) * Inv + 127U) / 255U;
  B   = ((Fg & 0xFFU) * Alpha + (Bg & 0xFFU) * Inv + 127U) / 255U;
  return (R << 16) | (G << 8) | B;
}

STATIC
UINT32
ToHwPixel (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN UINT32                    Rgb
  )
{
  if (S->BgrOrder) {
    return ((Rgb & 0x00FF0000U) >> 16) | (Rgb & 0x0000FF00U) | ((Rgb & 0x000000FFU) << 16);
  }
  return Rgb;
}

STATIC
UINT32
FromHwPixel (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN UINT32                    Raw
  )
{
  if (S->BgrOrder) {
    return ((Raw & 0x00FF0000U) >> 16) | (Raw & 0x0000FF00U) | ((Raw & 0x000000FFU) << 16);
  }
  return Raw & 0x00FFFFFFU;
}

STATIC
UINT32
ReadPixel (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y
  )
{
  if ((X < 0) || (Y < 0) || ((UINT32)X >= S->Width) || ((UINT32)Y >= S->Height)) {
    return UI_COLOR_BG_BOTTOM;
  }
  if (S->ShadowFb != NULL) {
    return S->ShadowFb[(UINTN)Y * S->Width + (UINTN)X];
  }
  return FromHwPixel (S, S->Fb[(UINTN)Y * S->Stride + (UINTN)X]);
}

STATIC
VOID
WritePixel (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN UINT32                    Rgb
  )
{
  if ((X < 0) || (Y < 0) || ((UINT32)X >= S->Width) || ((UINT32)Y >= S->Height)) {
    return;
  }
  if (S->ShadowFb != NULL) {
    S->ShadowFb[(UINTN)Y * S->Width + (UINTN)X] = Rgb;
  } else {
    S->Fb[(UINTN)Y * S->Stride + (UINTN)X] = ToHwPixel (S, Rgb);
  }
}

STATIC
VOID
BlendPixel (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN UINT32                    Rgb,
  IN UINT32                    Alpha
  )
{
  UINT32  Bg;

  if ((Alpha == 0U) || (X < 0) || (Y < 0) || ((UINT32)X >= S->Width) || ((UINT32)Y >= S->Height)) {
    return;
  }
  if (Alpha >= 255U) {
    WritePixel (S, X, Y, Rgb);
    return;
  }
  Bg = ReadPixel (S, X, Y);
  WritePixel (S, X, Y, BlendRgb (Bg, Rgb, Alpha));
}

STATIC
VOID
BlitRect (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H
  )
{
  INT32   X0;
  INT32   Y0;
  INT32   X1;
  INT32   Y1;
  INT32   Row;
  INT32   Col;
  UINT32  Span;

  if ((S->ShadowFb == NULL) || (S->Fb == NULL)) {
    return;
  }

  X0 = Clamp32 (X, 0, (INT32)S->Width);
  Y0 = Clamp32 (Y, 0, (INT32)S->Height);
  X1 = Clamp32 (X + W, 0, (INT32)S->Width);
  Y1 = Clamp32 (Y + H, 0, (INT32)S->Height);
  if ((X1 <= X0) || (Y1 <= Y0)) {
    return;
  }

  Span = (UINT32)(X1 - X0);
  for (Row = Y0; Row < Y1; Row++) {
    CONST UINT32  *Src = S->ShadowFb + (UINTN)Row * S->Width + (UINTN)X0;
    UINT32        *Dst = S->Fb + (UINTN)Row * S->Stride + (UINTN)X0;
    if (!S->BgrOrder) {
      CopyMem (Dst, Src, (UINTN)Span * sizeof (UINT32));
    } else {
      for (Col = 0; Col < (INT32)Span; Col++) {
        Dst[Col] = ToHwPixel (S, Src[Col]);
      }
    }
  }
}

//
// ------------------------- 轻量字符串拼接 -------------------------
//
STATIC
VOID
Str16Clear (
  OUT CHAR16  *Buf
  )
{
  Buf[0] = L'\0';
}

STATIC
VOID
Str16Append (
  IN OUT CHAR16        *Dst,
  IN     UINTN         DstChars,
  IN     CONST CHAR16  *Src
  )
{
  UINTN  Len = 0;
  UINTN  Idx = 0;

  if ((Dst == NULL) || (Src == NULL) || (DstChars == 0)) {
    return;
  }
  while ((Len < DstChars - 1) && (Dst[Len] != 0)) {
    Len++;
  }
  while ((Len < DstChars - 1) && (Src[Idx] != 0)) {
    Dst[Len++] = Src[Idx++];
  }
  Dst[Len] = L'\0';
}

STATIC
VOID
Str16AppendU32 (
  IN OUT CHAR16  *Dst,
  IN     UINTN   DstChars,
  IN     UINT32  Val
  )
{
  CHAR16  Tmp[16];
  UINTN   Count = 0;
  CHAR16  Out[16];
  UINTN   Idx;

  if (Val == 0) {
    Str16Append (Dst, DstChars, L"0");
    return;
  }
  while ((Val > 0) && (Count < 15)) {
    Tmp[Count++] = (CHAR16)(L'0' + (Val % 10U));
    Val /= 10U;
  }
  for (Idx = 0; Idx < Count; Idx++) {
    Out[Idx] = Tmp[Count - 1 - Idx];
  }
  Out[Count] = L'\0';
  Str16Append (Dst, DstChars, Out);
}

//
// ------------------------- 确定性背景渐变与环境光 -------------------------
//
STATIC
UINT32
EvalBackground (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y
  )
{
  UINT32  H   = (S->Height > 1U) ? (S->Height - 1U) : 1U;
  UINT32  T   = ((UINT32)Clamp32 (Y, 0, (INT32)H) * 255U) / H;
  UINT32  R   = (0x16U * (255U - T) + 0x0EU * T + 127U) / 255U;
  UINT32  G   = (0x1AU * (255U - T) + 0x11U * T + 127U) / 255U;
  UINT32  B   = (0x21U * (255U - T) + 0x16U * T + 127U) / 255U;
  INT32   Cx  = (INT32)(S->Width / 2U);
  INT32   Cy  = 295;
  INT32   Dx  = X - Cx;
  INT32   Dy  = (Y - Cy) * 2;
  INT64   D2  = (INT64)Dx * Dx + (INT64)Dy * Dy;
  INT64   Max = 1150LL * 1150LL;

  if (D2 < Max) {
    UINT32  W = (UINT32)(((Max - D2) * 100LL) / Max);
    W = (W * W) / 100U;
    R += (16U * W) / 100U;
    G += (22U * W) / 100U;
    B += (34U * W) / 100U;
    if (R > 255U) {
      R = 255U;
    }
    if (G > 255U) {
      G = 255U;
    }
    if (B > 255U) {
      B = 255U;
    }
  }

  return PackColor (R, G, B);
}

STATIC
VOID
FillBackgroundRect (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H
  )
{
  INT32  X0 = Clamp32 (X, 0, (INT32)S->Width);
  INT32  Y0 = Clamp32 (Y, 0, (INT32)S->Height);
  INT32  X1 = Clamp32 (X + W, 0, (INT32)S->Width);
  INT32  Y1 = Clamp32 (Y + H, 0, (INT32)S->Height);
  INT32  Py;
  INT32  Px;

  for (Py = Y0; Py < Y1; Py++) {
    if (S->ShadowFb != NULL) {
      UINT32  *RowPtr = S->ShadowFb + (UINTN)Py * S->Width;
      for (Px = X0; Px < X1; Px++) {
        RowPtr[Px] = EvalBackground (S, Px, Py);
      }
    } else {
      for (Px = X0; Px < X1; Px++) {
        WritePixel (S, Px, Py, EvalBackground (S, Px, Py));
      }
    }
  }
}

STATIC
VOID
DimRect (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H,
  IN UINT32                    TintRgb,
  IN UINT32                    Alpha
  )
{
  INT32  X0 = Clamp32 (X, 0, (INT32)S->Width);
  INT32  Y0 = Clamp32 (Y, 0, (INT32)S->Height);
  INT32  X1 = Clamp32 (X + W, 0, (INT32)S->Width);
  INT32  Y1 = Clamp32 (Y + H, 0, (INT32)S->Height);
  INT32  Py;
  INT32  Px;

  for (Py = Y0; Py < Y1; Py++) {
    if (S->ShadowFb != NULL) {
      UINT32  *RowPtr = S->ShadowFb + (UINTN)Py * S->Width;
      for (Px = X0; Px < X1; Px++) {
        RowPtr[Px] = BlendRgb (RowPtr[Px], TintRgb, Alpha);
      }
    } else {
      for (Px = X0; Px < X1; Px++) {
        BlendPixel (S, Px, Py, TintRgb, Alpha);
      }
    }
  }
}

//
// ------------------------- 抗锯齿几何图元（256 倍定点 SDF） -------------------------
//

// 返回点 (Px, Py) 到圆角矩形 [X, X+W) x [Y, Y+H) 的有符号距离 * 256（内部为负，外部为正）
STATIC
INT32
SdfRoundedBox256 (
  IN INT32  Px,
  IN INT32  Py,
  IN INT32  X,
  IN INT32  Y,
  IN INT32  W,
  IN INT32  H,
  IN INT32  R
  )
{
  INT32  Dx2 = Abs32 ((Px * 2 + 1) - (X * 2 + W)) - (W - 2 * R);
  INT32  Dy2 = Abs32 ((Py * 2 + 1) - (Y * 2 + H)) - (H - 2 * R);
  INT32  Qx  = (Dx2 > 0) ? (Dx2 * 128) : 0;
  INT32  Qy  = (Dy2 > 0) ? (Dy2 * 128) : 0;

  if ((Qx > 0) || (Qy > 0)) {
    UINT64  Dist = ISqrt64 ((UINT64)Qx * Qx + (UINT64)Qy * Qy);
    return (INT32)Dist - R * 256;
  }
  return ((Dx2 > Dy2) ? (Dx2 * 128) : (Dy2 * 128)) - R * 256;
}

STATIC
VOID
FillRectSolid (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H,
  IN UINT32                    Color
  )
{
  INT32  X0 = Clamp32 (X, 0, (INT32)S->Width);
  INT32  Y0 = Clamp32 (Y, 0, (INT32)S->Height);
  INT32  X1 = Clamp32 (X + W, 0, (INT32)S->Width);
  INT32  Y1 = Clamp32 (Y + H, 0, (INT32)S->Height);
  INT32  Py;
  INT32  Px;

  for (Py = Y0; Py < Y1; Py++) {
    if (S->ShadowFb != NULL) {
      UINT32  *RowPtr = S->ShadowFb + (UINTN)Py * S->Width;
      for (Px = X0; Px < X1; Px++) {
        RowPtr[Px] = Color;
      }
    } else {
      UINT32  Hw = ToHwPixel (S, Color);
      UINT32  *RowPtr = S->Fb + (UINTN)Py * S->Stride;
      for (Px = X0; Px < X1; Px++) {
        RowPtr[Px] = Hw;
      }
    }
  }
}

STATIC
VOID
FillRoundedRectAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H,
  IN INT32                     R,
  IN UINT32                    Color,
  IN UINT32                    Alpha
  )
{
  INT32  MaxR;
  INT32  Py;
  INT32  Px;

  if ((W <= 0) || (H <= 0) || (Alpha == 0U)) {
    return;
  }
  MaxR = (W < H ? W : H) / 2;
  if (R > MaxR) {
    R = MaxR;
  }

  // 中间非圆角区域走极速填充
  if (H > 2 * R) {
    if (Alpha >= 255U) {
      FillRectSolid (S, X, Y + R, W, H - 2 * R, Color);
    } else {
      DimRect (S, X, Y + R, W, H - 2 * R, Color, Alpha);
    }
  }
  if (W > 2 * R) {
    if (Alpha >= 255U) {
      FillRectSolid (S, X + R, Y, W - 2 * R, R, Color);
      FillRectSolid (S, X + R, Y + H - R, W - 2 * R, R, Color);
    } else {
      DimRect (S, X + R, Y, W - 2 * R, R, Color, Alpha);
      DimRect (S, X + R, Y + H - R, W - 2 * R, R, Color, Alpha);
    }
  }

  // 四个圆角区域逐像素抗锯齿
  for (Py = 0; Py < R; Py++) {
    for (Px = 0; Px < R; Px++) {
      INT32   Cx = X + Px;
      INT32   Cy = Y + Py;
      INT32   D  = SdfRoundedBox256 (Cx, Cy, X, Y, W, H, R);
      UINT32  Cov;

      if (D >= 128) {
        continue;
      }
      Cov = (D <= -128) ? 255U : (UINT32)(128 - D);
      Cov = (Cov * Alpha + 127U) / 255U;

      BlendPixel (S, X + Px, Y + Py, Color, Cov);
      BlendPixel (S, X + W - 1 - Px, Y + Py, Color, Cov);
      BlendPixel (S, X + Px, Y + H - 1 - Py, Color, Cov);
      BlendPixel (S, X + W - 1 - Px, Y + H - 1 - Py, Color, Cov);
    }
  }
}

STATIC
VOID
StrokeRoundedRectAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H,
  IN INT32                     R,
  IN INT32                     Thick,
  IN UINT32                    Color,
  IN UINT32                    Alpha
  )
{
  INT32  MaxR;
  INT32  Band;
  INT32  Py;
  INT32  Px;

  if ((W <= 0) || (H <= 0) || (Thick <= 0) || (Alpha == 0U)) {
    return;
  }
  MaxR = (W < H ? W : H) / 2;
  if (R > MaxR) {
    R = MaxR;
  }

  // 直线边框部分走快速填充
  if (W > 2 * R) {
    if (Alpha >= 255U) {
      FillRectSolid (S, X + R, Y, W - 2 * R, Thick, Color);
      FillRectSolid (S, X + R, Y + H - Thick, W - 2 * R, Thick, Color);
    } else {
      DimRect (S, X + R, Y, W - 2 * R, Thick, Color, Alpha);
      DimRect (S, X + R, Y + H - Thick, W - 2 * R, Thick, Color, Alpha);
    }
  }
  if (H > 2 * R) {
    if (Alpha >= 255U) {
      FillRectSolid (S, X, Y + R, Thick, H - 2 * R, Color);
      FillRectSolid (S, X + W - Thick, Y + R, Thick, H - 2 * R, Color);
    } else {
      DimRect (S, X, Y + R, Thick, H - 2 * R, Color, Alpha);
      DimRect (S, X + W - Thick, Y + R, Thick, H - 2 * R, Color, Alpha);
    }
  }

  // 四个圆角环带逐像素抗锯齿
  Band = R + 2;
  for (Py = 0; Py < Band; Py++) {
    for (Px = 0; Px < Band; Px++) {
      INT32   Cx    = X + Px;
      INT32   Cy    = Y + Py;
      INT32   Outer = SdfRoundedBox256 (Cx, Cy, X, Y, W, H, R);
      INT32   Inner = Outer + Thick * 256;
      UINT32  CovOut;
      UINT32  CovIn;
      UINT32  Cov;

      if ((Outer >= 128) || (Inner <= -128)) {
        continue;
      }
      // 跳过已经由直线边框画过的纯直边像素
      if ((Px >= R) && (Py >= R)) {
        continue;
      }
      if ((Px >= R) || (Py >= R)) {
        continue;
      }
      CovOut = (Outer <= -128) ? 255U : (UINT32)(128 - Outer);
      CovIn  = (Inner >= 128) ? 255U : (UINT32)(128 + Inner);
      Cov    = (CovOut * CovIn) / 255U;
      Cov    = (Cov * Alpha + 127U) / 255U;

      BlendPixel (S, X + Px, Y + Py, Color, Cov);
      BlendPixel (S, X + W - 1 - Px, Y + Py, Color, Cov);
      BlendPixel (S, X + Px, Y + H - 1 - Py, Color, Cov);
      BlendPixel (S, X + W - 1 - Px, Y + H - 1 - Py, Color, Cov);
    }
  }
}

STATIC
VOID
DrawCardGlow (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X,
  IN INT32                     Y,
  IN INT32                     W,
  IN INT32                     H,
  IN INT32                     R,
  IN INT32                     Spread,
  IN UINT32                    GlowColor,
  IN UINT32                    MaxAlpha
  )
{
  INT32  Py;
  INT32  Px;

  // 上下直边外发光
  for (Py = 1; Py <= Spread; Py++) {
    UINT32  T = (UINT32)(Spread + 1 - Py);
    UINT32  A = (MaxAlpha * T * T) / (UINT32)(Spread * Spread);
    if (W > 2 * R) {
      DimRect (S, X + R, Y - Py, W - 2 * R, 1, GlowColor, A);
      DimRect (S, X + R, Y + H - 1 + Py, W - 2 * R, 1, GlowColor, A);
    }
  }
  // 左右直边外发光
  for (Px = 1; Px <= Spread; Px++) {
    UINT32  T = (UINT32)(Spread + 1 - Px);
    UINT32  A = (MaxAlpha * T * T) / (UINT32)(Spread * Spread);
    if (H > 2 * R) {
      DimRect (S, X - Px, Y + R, 1, H - 2 * R, GlowColor, A);
      DimRect (S, X + W - 1 + Px, Y + R, 1, H - 2 * R, GlowColor, A);
    }
  }
  // 四个圆角外发光
  for (Py = -Spread; Py < R; Py++) {
    for (Px = -Spread; Px < R; Px++) {
      INT32   D = SdfRoundedBox256 (X + Px, Y + Py, X, Y, W, H, R);
      INT32   Sp256 = Spread * 256;
      UINT32  T;
      UINT32  A;

      if ((D <= 0) || (D >= Sp256)) {
        continue;
      }
      T = (UINT32)(Sp256 - D);
      A = (UINT32)(((UINT64)MaxAlpha * T * T) / ((UINT64)Sp256 * Sp256));
      if (A == 0U) {
        continue;
      }
      BlendPixel (S, X + Px, Y + Py, GlowColor, A);
      BlendPixel (S, X + W - 1 - Px, Y + Py, GlowColor, A);
      BlendPixel (S, X + Px, Y + H - 1 - Py, GlowColor, A);
      BlendPixel (S, X + W - 1 - Px, Y + H - 1 - Py, GlowColor, A);
    }
  }
}

STATIC
VOID
FillCircleAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     R256,
  IN UINT32                    Color,
  IN UINT32                    Alpha
  )
{
  INT32  Bound = (R256 + 511) / 256;
  INT32  Dy;
  INT32  Dx;

  for (Dy = -Bound; Dy <= Bound; Dy++) {
    for (Dx = -Bound; Dx <= Bound; Dx++) {
      INT32   D256 = (INT32)ISqrt64 ((UINT64)((INT64)Dx * Dx + (INT64)Dy * Dy) * 65536ULL) - R256;
      UINT32  Cov;

      if (D256 >= 128) {
        continue;
      }
      Cov = (D256 <= -128) ? 255U : (UINT32)(128 - D256);
      Cov = (Cov * Alpha + 127U) / 255U;
      BlendPixel (S, Cx + Dx, Cy + Dy, Color, Cov);
    }
  }
}

STATIC
VOID
StrokeCircleArcAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     R256,
  IN INT32                     HalfThick256,
  IN BOOLEAN                   GapTop,
  IN INT32                     GapHalfX,
  IN UINT32                    Color,
  IN UINT32                    Alpha
  )
{
  INT32  Bound = (R256 + HalfThick256 + 511) / 256;
  INT32  Dy;
  INT32  Dx;

  for (Dy = -Bound; Dy <= Bound; Dy++) {
    for (Dx = -Bound; Dx <= Bound; Dx++) {
      INT32   Dist;
      INT32   Edge;
      UINT32  Cov;

      if (GapTop && (Dy < 0) && (Abs32 (Dx) < GapHalfX)) {
        continue;
      }
      Dist = (INT32)ISqrt64 ((UINT64)((INT64)Dx * Dx + (INT64)Dy * Dy) * 65536ULL);
      Edge = Abs32 (Dist - R256) - HalfThick256;
      if (Edge >= 128) {
        continue;
      }
      Cov = (Edge <= -128) ? 255U : (UINT32)(128 - Edge);
      Cov = (Cov * Alpha + 127U) / 255U;
      BlendPixel (S, Cx + Dx, Cy + Dy, Color, Cov);
    }
  }
}

STATIC
VOID
DrawCapsuleAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     X0,
  IN INT32                     Y0,
  IN INT32                     X1,
  IN INT32                     Y1,
  IN INT32                     Radius256,
  IN UINT32                    Color,
  IN UINT32                    Alpha
  )
{
  INT32  Pad   = (Radius256 + 511) / 256;
  INT32  MinX  = (X0 < X1 ? X0 : X1) - Pad;
  INT32  MaxX  = (X0 > X1 ? X0 : X1) + Pad;
  INT32  MinY  = (Y0 < Y1 ? Y0 : Y1) - Pad;
  INT32  MaxY  = (Y0 > Y1 ? Y0 : Y1) + Pad;
  INT64  Vx    = (INT64)(X1 - X0);
  INT64  Vy    = (INT64)(Y1 - Y0);
  INT64  LenSq = Vx * Vx + Vy * Vy;
  INT32  Py;
  INT32  Px;

  for (Py = MinY; Py <= MaxY; Py++) {
    for (Px = MinX; Px <= MaxX; Px++) {
      INT64   Wx = (INT64)(Px - X0);
      INT64   Wy = (INT64)(Py - Y0);
      INT64   Dx256;
      INT64   Dy256;
      INT32   D256;
      UINT32  Cov;

      if (LenSq == 0) {
        Dx256 = Wx * 256;
        Dy256 = Wy * 256;
      } else {
        INT64  T256 = ((Wx * Vx + Wy * Vy) * 256) / LenSq;
        if (T256 < 0) {
          T256 = 0;
        } else if (T256 > 256) {
          T256 = 256;
        }
        Dx256 = Wx * 256 - Vx * T256;
        Dy256 = Wy * 256 - Vy * T256;
      }

      D256 = (INT32)ISqrt64 ((UINT64)(Dx256 * Dx256 + Dy256 * Dy256)) - Radius256;
      if (D256 >= 128) {
        continue;
      }
      Cov = (D256 <= -128) ? 255U : (UINT32)(128 - D256);
      Cov = (Cov * Alpha + 127U) / 255U;
      BlendPixel (S, Px, Py, Color, Cov);
    }
  }
}

//
// ------------------------- 4bpp 抗锯齿字体渲染 -------------------------
//
STATIC
CONST TB710FU_GLYPH *
FindGlyph (
  IN CONST TB710FU_GLYPH  *Table,
  IN UINT32               Count,
  IN UINT32               Codepoint
  )
{
  UINT32  Low  = 0;
  UINT32  High = Count;

  while (Low < High) {
    UINT32  Mid = (Low + High) / 2U;
    if (Table[Mid].Codepoint == Codepoint) {
      return &Table[Mid];
    }
    if (Table[Mid].Codepoint < Codepoint) {
      Low = Mid + 1U;
    } else {
      High = Mid;
    }
  }
  return NULL;
}

STATIC
UINT32
NextCodepoint (
  IN     CONST CHAR16  *Text,
  IN OUT UINTN         *Index
  )
{
  UINT32  Code = Text[*Index];

  (*Index)++;
  if ((Code >= 0xD800U) && (Code <= 0xDBFFU) && (Text[*Index] != 0)) {
    UINT32  Low = Text[*Index];
    if ((Low >= 0xDC00U) && (Low <= 0xDFFFU)) {
      Code = 0x10000U + ((Code - 0xD800U) << 10) + (Low - 0xDC00U);
      (*Index)++;
    }
  }
  return Code;
}

STATIC
VOID
GetFontSet (
  IN  UI_FONT_KIND         Kind,
  OUT CONST TB710FU_GLYPH  **Table,
  OUT CONST UINT8          **Bitmap,
  OUT UINT32               *Count,
  OUT UINT32               *Px
  )
{
  if (Kind == FONT_TITLE) {
    *Table  = gTb710fuFontTitle;
    *Bitmap = gTb710fuFontTitleBitmap;
    *Count  = TB710FU_FONT_TITLE_COUNT;
    *Px     = TB710FU_FONT_TITLE_PX;
  } else if (Kind == FONT_BODY) {
    *Table  = gTb710fuFontBody;
    *Bitmap = gTb710fuFontBodyBitmap;
    *Count  = TB710FU_FONT_BODY_COUNT;
    *Px     = TB710FU_FONT_BODY_PX;
  } else {
    *Table  = gTb710fuFontSmall;
    *Bitmap = gTb710fuFontSmallBitmap;
    *Count  = TB710FU_FONT_SMALL_COUNT;
    *Px     = TB710FU_FONT_SMALL_PX;
  }
}

STATIC
UINT32
WhitespaceAdvance (
  IN UINT32        Code,
  IN UI_FONT_KIND  Kind
  )
{
  UINT32  Base = (Kind == FONT_TITLE) ? 20U : ((Kind == FONT_BODY) ? 14U : 9U);

  if ((Code == 0x0020U) || (Code == 0x00A0U)) {
    return Base;
  }
  if (Code == 0x3000U) {
    return Base * 3U;
  }
  if (Code == 0x0009U) {
    return Base * 4U;
  }
  return 0;
}

STATIC
UINT32
MeasureText (
  IN CONST CHAR16  *Text,
  IN UI_FONT_KIND  Kind
  )
{
  CONST TB710FU_GLYPH  *Table;
  CONST UINT8          *Bitmap;
  UINT32               Count;
  UINT32               Px;
  UINTN                Index = 0;
  UINT32               Total = 0;

  if (Text == NULL) {
    return 0;
  }
  GetFontSet (Kind, &Table, &Bitmap, &Count, &Px);
  (VOID)Bitmap;

  while (Text[Index] != 0) {
    UINT32               Code = NextCodepoint (Text, &Index);
    UINT32               Ws   = WhitespaceAdvance (Code, Kind);
    CONST TB710FU_GLYPH  *Glyph;

    if (Ws != 0) {
      Total += Ws;
      continue;
    }
    Glyph = FindGlyph (Table, Count, Code);
    Total += (Glyph != NULL) ? Glyph->Advance : (Px / 2U);
  }
  return Total;
}

STATIC
VOID
DrawGlyph4bpp (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST TB710FU_GLYPH       *Glyph,
  IN CONST UINT8               *Bitmap,
  IN INT32                     X,
  IN INT32                     Y,
  IN UINT32                    Color,
  IN UINT32                    Alpha
  )
{
  UINT32  RowBytes = (Glyph->Width + 1U) / 2U;
  UINT32  Row;
  UINT32  Col;

  for (Row = 0; Row < Glyph->Height; Row++) {
    INT32        Py   = Y + (INT32)Glyph->BearingY + (INT32)Row;
    CONST UINT8  *Line = Bitmap + Glyph->BitmapOffset + Row * RowBytes;
    if ((Py < 0) || ((UINT32)Py >= S->Height)) {
      continue;
    }
    for (Col = 0; Col < Glyph->Width; Col++) {
      UINT8   Byte = Line[Col >> 1];
      UINT32  Val  = ((Col & 1U) == 0U) ? ((Byte >> 4) & 0x0FU) : (Byte & 0x0FU);
      if (Val != 0U) {
        UINT32  PixA = (Val * 17U * Alpha + 127U) / 255U;
        BlendPixel (S, X + (INT32)Glyph->BearingX + (INT32)Col, Py, Color, PixA);
      }
    }
  }
}

STATIC
VOID
DrawTextAlpha (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST CHAR16              *Text,
  IN INT32                     X,
  IN INT32                     Y,
  IN UINT32                    Color,
  IN UINT32                    Alpha,
  IN UI_FONT_KIND              Kind
  )
{
  CONST TB710FU_GLYPH  *Table;
  CONST UINT8          *Bitmap;
  UINT32               Count;
  UINT32               Px;
  UINTN                Index = 0;
  INT32                PenX  = X;

  if ((Text == NULL) || (Alpha == 0U)) {
    return;
  }
  GetFontSet (Kind, &Table, &Bitmap, &Count, &Px);

  while (Text[Index] != 0) {
    UINT32               Code = NextCodepoint (Text, &Index);
    UINT32               Ws   = WhitespaceAdvance (Code, Kind);
    CONST TB710FU_GLYPH  *Glyph;

    if (Ws != 0) {
      PenX += (INT32)Ws;
      continue;
    }
    Glyph = FindGlyph (Table, Count, Code);
    if (Glyph != NULL) {
      DrawGlyph4bpp (S, Glyph, Bitmap, PenX, Y, Color, Alpha);
      PenX += (INT32)Glyph->Advance;
    } else {
      StrokeRoundedRectAA (S, PenX + 2, Y + 4, (INT32)(Px / 2U), (INT32)(Px * 3U / 4U), 3, 2, Color, Alpha);
      PenX += (INT32)(Px / 2U + 6U);
    }
  }
}

STATIC
VOID
DrawTextCentered (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST CHAR16              *Text,
  IN INT32                     CenterX,
  IN INT32                     Y,
  IN UINT32                    Color,
  IN UI_FONT_KIND              Kind
  )
{
  UINT32  W = MeasureText (Text, Kind);
  DrawTextAlpha (S, Text, CenterX - (INT32)(W / 2U), Y, Color, 255U, Kind);
}

//
// ------------------------- 矢量图标绘制（抗锯齿 SDF） -------------------------
//

#if TB710FU_MACOS
#else
// 抗锯齿实心椭圆（Center=Cx,Cy，半轴 Rx,Ry，Alpha 0..255）
STATIC
VOID
FillEllipseAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     Rx,
  IN INT32                     Ry,
  IN UINT32                    Rgb,
  IN UINT32                    Alpha
  )
{
  INT32  Dx;
  INT32  Dy;

  if ((Rx <= 0) || (Ry <= 0)) {
    return;
  }
  for (Dy = -Ry - 2; Dy <= Ry + 2; Dy++) {
    for (Dx = -Rx - 2; Dx <= Rx + 2; Dx++) {
      INT64  X = ((INT64)Dx * 65536LL) / Rx;
      INT64  Y = ((INT64)Dy * 65536LL) / Ry;
      INT64  D = (INT64)ISqrt64 ((UINT64)(X * X + Y * Y)) - 65536LL;
      UINT32 Cov;

      if (D >= 256) {
        continue;
      }
      Cov = (D <= -256) ? 255U : (UINT32)(128 - (D >> 1));
      BlendPixel (S, Cx + Dx, Cy + Dy, Rgb, (Cov * Alpha) / 255U);
    }
  }
}

// Linux Tux 企鹅图标（Scale=100 为基准，BodyColor/BellyColor 可反色适配背景）
STATIC
VOID
DrawTux (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     Scale,
  IN UINT32                    BodyColor,
  IN UINT32                    BellyColor
  )
{
  INT32  U = Scale;

  // 双脚（橙黄）
  FillEllipseAA (S, Cx - 12 * U / 100, Cy + 37 * U / 100, 11 * U / 100, 5 * U / 100, 0x00F5B823U, 255U);
  FillEllipseAA (S, Cx + 12 * U / 100, Cy + 37 * U / 100, 11 * U / 100, 5 * U / 100, 0x00F5B823U, 255U);
  // 两侧翅膀
  FillEllipseAA (S, Cx - 24 * U / 100, Cy + 8 * U / 100, 7 * U / 100, 18 * U / 100, BodyColor, 255U);
  FillEllipseAA (S, Cx + 24 * U / 100, Cy + 8 * U / 100, 7 * U / 100, 18 * U / 100, BodyColor, 255U);
  // 身体与头
  FillEllipseAA (S, Cx, Cy + 10 * U / 100, 25 * U / 100, 30 * U / 100, BodyColor, 255U);
  FillEllipseAA (S, Cx, Cy - 20 * U / 100, 19 * U / 100, 18 * U / 100, BodyColor, 255U);
  // 腹部
  FillEllipseAA (S, Cx + 2 * U / 100, Cy + 14 * U / 100, 16 * U / 100, 23 * U / 100, BellyColor, 255U);
  // 眼白与瞳孔
  FillEllipseAA (S, Cx - 7 * U / 100, Cy - 23 * U / 100, 5 * U / 100, 6 * U / 100, 0x00FFFFFFU, 255U);
  FillEllipseAA (S, Cx + 7 * U / 100, Cy - 23 * U / 100, 5 * U / 100, 6 * U / 100, 0x00FFFFFFU, 255U);
  FillCircleAA (S, Cx - 6 * U / 100, Cy - 22 * U / 100, 2 * U * 256 / 100, 0x00101820U, 255U);
  FillCircleAA (S, Cx + 8 * U / 100, Cy - 22 * U / 100, 2 * U * 256 / 100, 0x00101820U, 255U);
  // 喙
  FillEllipseAA (S, Cx, Cy - 14 * U / 100, 8 * U / 100, 4 * U / 100, 0x00F5B823U, 255U);
}

#endif
STATIC
VOID
DrawHeroEmblem (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     Radius
  )
{
  INT32  Dy;
  INT32  Dx;

  // 外圈柔和光晕
  for (Dy = -(Radius + 18); Dy <= (Radius + 18); Dy++) {
    for (Dx = -(Radius + 18); Dx <= (Radius + 18); Dx++) {
      INT32  D = (INT32)ISqrt64 ((UINT64)((INT64)Dx * Dx + (INT64)Dy * Dy) * 65536ULL) - Radius * 256;
      if ((D > 0) && (D < 18 * 256)) {
        UINT32  T = (UINT32)(18 * 256 - D);
        UINT32  A = (UINT32)((46ULL * T * T) / ((UINT64)(18 * 256) * (18 * 256)));
        BlendPixel (S, Cx + Dx, Cy + Dy, UI_COLOR_ACCENT, A);
      }
    }
  }

  // 深色玻璃渐变圆盘
  for (Dy = -Radius - 1; Dy <= Radius + 1; Dy++) {
    for (Dx = -Radius - 1; Dx <= Radius + 1; Dx++) {
      INT32   D = (INT32)ISqrt64 ((UINT64)((INT64)Dx * Dx + (INT64)Dy * Dy) * 65536ULL) - Radius * 256;
      UINT32  Cov;
      INT32   T;
      UINT32  Bg;

      if (D >= 128) {
        continue;
      }
      Cov = (D <= -128) ? 255U : (UINT32)(128 - D);
      T   = Clamp32 (((Dy + Radius) * 255) / (2 * Radius), 0, 255);
      Bg  = BlendRgb (0x00263142U, 0x00131820U, (UINT32)T);
      BlendPixel (S, Cx + Dx, Cy + Dy, Bg, Cov);
    }
  }

  // 精致双层圆环边框
  StrokeCircleArcAA (S, Cx, Cy, (Radius - 2) * 256, 384, FALSE, 0, 0x004F7FB8U, 210U);
  StrokeCircleArcAA (S, Cx, Cy, (Radius - 8) * 256, 160, FALSE, 0, 0x0093C5FDU, 70U);

#if TB710FU_MACOS
  DrawCapsuleAA (S, Cx - 28, Cy - 30, Cx + 28, Cy + 30, 1280, UI_COLOR_ACCENT_SOFT, 255U);
  DrawCapsuleAA (S, Cx + 28, Cy - 30, Cx - 28, Cy + 30, 1280, UI_COLOR_TEXT, 255U);
#else
  // 居中 Linux Tux 企鹅徽标（深色圆盘上用亮身深腹反色）
  DrawTux (S, Cx, Cy + 4, 105, 0x00E6F2FFU, 0x00263142U);
#endif
}

STATIC
VOID
DrawCardIcon (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN TB710FU_UI_ICON           Icon,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN UINT32                    Color,
  IN UINT32                    CardBg
  )
{
  switch (Icon) {
    case UI_ICON_UNIXNU:
#if TB710FU_MACOS
      DrawCapsuleAA (S, Cx - 26, Cy - 28, Cx + 26, Cy + 28, 1280, Color, 255U);
      DrawCapsuleAA (S, Cx + 26, Cy - 28, Cx - 26, Cy + 28, 1280, BlendRgb (Color, UI_COLOR_TEXT, 70U), 255U);
#else
      // Linux Tux 企鹅（经典黑身白腹 + 橙黄喙脚）
      DrawTux (S, Cx, Cy, 90, 0x001B2430U, 0x00FFFFFFU);
#endif
      break;

    case UI_ICON_ANDROID:
      // 经典 Android 机器人头部（半圆头 + 双触角 + 双眼）
      {
        INT32  R = 34;
        INT32  Dy;
        INT32  Dx;

        // 双触角
        DrawCapsuleAA (S, Cx - 14, Cy - 14, Cx - 25, Cy - 33, 640, Color, 255U);
        DrawCapsuleAA (S, Cx + 14, Cy - 14, Cx + 25, Cy - 33, 640, Color, 255U);

        // 半圆穹顶（底部在 Cy + 16）
        for (Dy = -R - 1; Dy <= 2; Dy++) {
          for (Dx = -R - 1; Dx <= R + 1; Dx++) {
            INT32   D = (INT32)ISqrt64 ((UINT64)((INT64)Dx * Dx + (INT64)Dy * Dy) * 65536ULL) - R * 256;
            UINT32  Cov;
            if ((D >= 128) || (Dy > 0)) {
              continue;
            }
            Cov = (D <= -128) ? 255U : (UINT32)(128 - D);
            BlendPixel (S, Cx + Dx, Cy + 18 + Dy, Color, Cov);
          }
        }
        // 底部平滑圆角矩形收边
        FillRoundedRectAA (S, Cx - R, Cy + 12, R * 2, 10, 4, Color, 255U);
        // 双眼（镂空卡片底色）
        FillCircleAA (S, Cx - 13, Cy + 4, 1024, CardBg, 255U);
        FillCircleAA (S, Cx + 13, Cy + 4, 1024, CardBg, 255U);
      }
      break;

    case UI_ICON_FASTBOOT:
    case UI_ICON_FASTBOOTD:
      // 终端命令提示符 >_
      DrawCapsuleAA (S, Cx - 30, Cy - 22, Cx - 6, Cy - 2, 1150, Color, 255U);
      DrawCapsuleAA (S, Cx - 6, Cy - 2, Cx - 30, Cy + 18, 1150, Color, 255U);
      DrawCapsuleAA (S, Cx + 4, Cy + 18, Cx + 32, Cy + 18, 1150, Color, 255U);
      if (Icon == UI_ICON_FASTBOOTD) {
        FillCircleAA (S, Cx + 28, Cy - 18, 1408, UI_COLOR_CYAN, 255U);
      }
      break;

    case UI_ICON_RECOVERY:
      // 盾牌/恢复十字徽标
      StrokeRoundedRectAA (S, Cx - 30, Cy - 30, 60, 60, 16, 6, Color, 255U);
      DrawCapsuleAA (S, Cx, Cy - 14, Cx, Cy + 14, 960, Color, 255U);
      DrawCapsuleAA (S, Cx - 14, Cy, Cx + 14, Cy, 960, Color, 255U);
      break;

    case UI_ICON_TOOLS:
      // 现代 2x2 圆角工具格图标
      FillRoundedRectAA (S, Cx - 30, Cy - 30, 25, 25, 7, Color, 255U);
      FillRoundedRectAA (S, Cx + 5, Cy - 30, 25, 25, 7, Color, 175U);
      FillRoundedRectAA (S, Cx - 30, Cy + 5, 25, 25, 7, Color, 175U);
      StrokeRoundedRectAA (S, Cx + 5, Cy + 5, 25, 25, 7, 5, Color, 255U);
      break;

    case UI_ICON_REBOOT:
      // 精致环形重启箭头
      StrokeCircleArcAA (S, Cx, Cy, 27 * 256, 1024, TRUE, 11, Color, 255U);
      DrawCapsuleAA (S, Cx + 10, Cy - 26, Cx + 24, Cy - 26, 900, Color, 255U);
      DrawCapsuleAA (S, Cx + 10, Cy - 26, Cx + 10, Cy - 12, 900, Color, 255U);
      break;

    case UI_ICON_EDL:
      // 紧急下载芯片/向下箭头
      DrawCapsuleAA (S, Cx, Cy - 28, Cx, Cy + 10, 1150, Color, 255U);
      DrawCapsuleAA (S, Cx - 16, Cy - 4, Cx, Cy + 12, 1150, Color, 255U);
      DrawCapsuleAA (S, Cx + 16, Cy - 4, Cx, Cy + 12, 1150, Color, 255U);
      DrawCapsuleAA (S, Cx - 26, Cy + 24, Cx + 26, Cy + 24, 1150, Color, 255U);
      break;

    case UI_ICON_RESET_SLOT:
      // A/B 双向切换箭头
      DrawCapsuleAA (S, Cx - 28, Cy - 12, Cx + 26, Cy - 12, 1024, Color, 255U);
      DrawCapsuleAA (S, Cx + 12, Cy - 24, Cx + 26, Cy - 12, 1024, Color, 255U);
      DrawCapsuleAA (S, Cx - 26, Cy + 12, Cx + 28, Cy + 12, 1024, Color, 255U);
      DrawCapsuleAA (S, Cx - 12, Cy + 24, Cx - 26, Cy + 12, 1024, Color, 255U);
      break;

    case UI_ICON_SYSINFO:
      // 圆形信息图标 i
      StrokeCircleArcAA (S, Cx, Cy, 30 * 256, 896, FALSE, 0, Color, 255U);
      FillCircleAA (S, Cx, Cy - 13, 1150, Color, 255U);
      DrawCapsuleAA (S, Cx, Cy - 2, Cx, Cy + 17, 1024, Color, 255U);
      break;

    case UI_ICON_SERIAL:
      // 串口波形/诊断脉冲图标
      StrokeRoundedRectAA (S, Cx - 34, Cy - 24, 68, 48, 12, 5, Color, 210U);
      DrawCapsuleAA (S, Cx - 22, Cy, Cx - 11, Cy, 820, Color, 255U);
      DrawCapsuleAA (S, Cx - 11, Cy, Cx - 4, Cy - 13, 820, Color, 255U);
      DrawCapsuleAA (S, Cx - 4, Cy - 13, Cx + 6, Cy + 13, 820, Color, 255U);
      DrawCapsuleAA (S, Cx + 6, Cy + 13, Cx + 13, Cy, 820, Color, 255U);
      DrawCapsuleAA (S, Cx + 13, Cy, Cx + 22, Cy, 820, Color, 255U);
      break;

    case UI_ICON_SHUTDOWN:
      // 标准 IEC 电源图标
      StrokeCircleArcAA (S, Cx, Cy + 2, 26 * 256, 1024, TRUE, 12, Color, 255U);
      DrawCapsuleAA (S, Cx, Cy - 30, Cx, Cy - 2, 1024, Color, 255U);
      break;
  }
}

STATIC
VOID
DrawBatteryWidget (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     RightX,
  IN INT32                     CenterY,
  IN CONST TB710FU_UI_STATE    *State
  )
{
  CHAR16  Text[48];
  UINT32  TextW;
  INT32   IconW = 58;
  INT32   IconH = 30;
  INT32   IconX;
  INT32   IconY = CenterY - IconH / 2;
  INT32   FillW;
  UINT32  FillColor;

  Str16Clear (Text);
  if (State->HasBattery) {
    Str16AppendU32 (Text, 48, State->BatteryPercent);
    Str16Append (Text, 48, L"%");
    if (State->BatteryCharging) {
      Str16Append (Text, 48, L" · 充电中");
    } else if (State->BatteryFull) {
      Str16Append (Text, 48, L" · 已充满");
    }
  } else {
    Str16Append (Text, 48, L"电池不可用");
  }

  TextW = MeasureText (Text, FONT_SMALL);
  DrawTextAlpha (S, Text, RightX - (INT32)TextW, CenterY - 20,
                 State->HasBattery ? UI_COLOR_TEXT : UI_COLOR_WARN, 230U, FONT_SMALL);

  if (State->HasBattery) {
    IconX = RightX - (INT32)TextW - IconW - 22;
    StrokeRoundedRectAA (S, IconX, IconY, IconW, IconH, 7, 3, UI_COLOR_SUBTEXT, 230U);
    FillRoundedRectAA (S, IconX + IconW + 1, IconY + 9, 5, IconH - 18, 2, UI_COLOR_SUBTEXT, 230U);

    FillColor = (State->BatteryPercent < 15U) ? UI_COLOR_DANGER :
                ((State->BatteryCharging || State->BatteryFull) ? UI_COLOR_OK : UI_COLOR_ACCENT_SOFT);
    FillW = (INT32)(((UINT32)(IconW - 10) * (UINT32)State->BatteryPercent) / 100U);
    if ((FillW < 4) && (State->BatteryPercent > 0U)) {
      FillW = 4;
    }
    if (FillW > 0) {
      FillRoundedRectAA (S, IconX + 5, IconY + 5, FillW, IconH - 10, 4, FillColor, 255U);
    }
  }
}

//
// ------------------------- 几何布局查询 -------------------------
//
VOID
UiGetCardRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  IN  UINTN                     Index,
  OUT TB710FU_UI_RECT           *Rect
  )
{
  INT32  TotalW = UI_CARD_W * 3 + UI_CARD_GAP_X * 2;
  INT32  StartX = ((INT32)Surface->Width - TotalW) / 2;
  INT32  Row    = (INT32)(Index / 3U);
  INT32  Col    = (INT32)(Index % 3U);

  Rect->X = StartX + Col * (UI_CARD_W + UI_CARD_GAP_X);
  Rect->Y = UI_GRID_TOP_Y + Row * (UI_CARD_H + UI_CARD_GAP_Y);
  Rect->W = UI_CARD_W;
  Rect->H = UI_CARD_H;
}

VOID
UiGetTabRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  IN  UINT8                     TabIndex,
  OUT TB710FU_UI_RECT           *Rect
  )
{
  INT32  PillX = ((INT32)Surface->Width - UI_TAB_TOTAL_W) / 2;
  INT32  HalfW = (UI_TAB_TOTAL_W - 12) / 2;

  Rect->X = PillX + 6 + ((TabIndex == 0) ? 0 : HalfW);
  Rect->Y = UI_TAB_Y + 6;
  Rect->W = HalfW;
  Rect->H = UI_TAB_H - 12;
}

VOID
UiGetConfirmBoxRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  OUT TB710FU_UI_RECT           *Rect
  )
{
  Rect->W = 1320;
  Rect->H = 520;
  Rect->X = ((INT32)Surface->Width - Rect->W) / 2;
  Rect->Y = ((INT32)Surface->Height - Rect->H) / 2;
}

VOID
UiGetConfirmButtonRect (
  IN  CONST TB710FU_UI_SURFACE  *Surface,
  IN  BOOLEAN                   IsYesButton,
  OUT TB710FU_UI_RECT           *Rect
  )
{
  TB710FU_UI_RECT  Box;
  INT32            BtnW = 380;
  INT32            BtnH = 104;
  INT32            Gap  = 64;
  INT32            StartX;

  UiGetConfirmBoxRect (Surface, &Box);
  StartX  = Box.X + (Box.W - (BtnW * 2 + Gap)) / 2;
  Rect->W = BtnW;
  Rect->H = BtnH;
  Rect->Y = Box.Y + Box.H - BtnH - 56;
  Rect->X = IsYesButton ? (StartX + BtnW + Gap) : StartX;
}

BOOLEAN
UiRectContains (
  IN CONST TB710FU_UI_RECT  *Rect,
  IN INT32                  X,
  IN INT32                  Y
  )
{
  return (X >= Rect->X) && (X < Rect->X + Rect->W) &&
         (Y >= Rect->Y) && (Y < Rect->Y + Rect->H);
}

//
// ------------------------- 组件绘制 -------------------------
//
STATIC
VOID
DrawTopBarInternal (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST TB710FU_UI_STATE    *State
  )
{
  INT32   MarginX = 72;
  INT32   CenterY = 66;
  CHAR16  PillText[96];
  UINT32  PillTextW;
  INT32   PillW;
  INT32   PillH   = 48;
  INT32   PillX;
  INT32   PillY   = CenterY - PillH / 2;
  INT32   RightEdge;
  CHAR16  BatStr[48];
  UINT32  BatW;

  // 左上角精简系统遥测
  DrawTextAlpha (S, State->TopLeft, MarginX, CenterY - 20, UI_COLOR_MUTED, 235U, FONT_SMALL);

  // 右上角电量
  RightEdge = (INT32)S->Width - MarginX;
  DrawBatteryWidget (S, RightEdge, CenterY, State);

  // 估算电池组件左边界，避免倒计时胶囊与电量重叠
  Str16Clear (BatStr);
  if (State->HasBattery) {
    Str16AppendU32 (BatStr, 48, State->BatteryPercent);
    Str16Append (BatStr, 48, L"%");
    if (State->BatteryCharging) {
      Str16Append (BatStr, 48, L" · 充电中");
    } else if (State->BatteryFull) {
      Str16Append (BatStr, 48, L" · 已充满");
    }
    BatW = MeasureText (BatStr, FONT_SMALL) + 92U;
  } else {
    BatW = MeasureText (L"电池不可用", FONT_SMALL) + 12U;
  }

  // 自动启动倒计时胶囊
  Str16Clear (PillText);
  if (State->SecondsLeft != 0xFFFFFFFFU) {
    Str16AppendU32 (PillText, 96, State->SecondsLeft);
    Str16Append (PillText, 96, L"s 后自动进入 ");
    Str16Append (PillText, 96, State->DefaultLabel);
  } else {
    Str16Append (PillText, 96, L"已暂停自动启动");
  }

  PillTextW = MeasureText (PillText, FONT_SMALL);
  PillW     = (INT32)PillTextW + 52;
  PillX     = RightEdge - (INT32)BatW - 34 - PillW;

  if (State->SecondsLeft != 0xFFFFFFFFU) {
    FillRoundedRectAA (S, PillX, PillY, PillW, PillH, 24, 0x00262118U, 230U);
    StrokeRoundedRectAA (S, PillX, PillY, PillW, PillH, 24, 2, UI_COLOR_WARN, 175U);
    DrawTextAlpha (S, PillText, PillX + 26, CenterY - 20, UI_COLOR_WARN, 255U, FONT_SMALL);
  } else {
    FillRoundedRectAA (S, PillX, PillY, PillW, PillH, 24, 0x001B2029U, 210U);
    StrokeRoundedRectAA (S, PillX, PillY, PillW, PillH, 24, 2, COLOR_CARD_BORDER, 180U);
    DrawTextAlpha (S, PillText, PillX + 26, CenterY - 20, UI_COLOR_SUBTEXT, 220U, FONT_SMALL);
  }
}

STATIC
VOID
DrawHeroHeaderInternal (
  IN CONST TB710FU_UI_SURFACE  *S
  )
{
#if TB710FU_MACOS
  CONST CHAR16  *Brand = L"UniXNU";
#else
  CONST CHAR16  *Brand = L"Linux";
#endif
  CONST CHAR16  *Sub   = L"Lenovo TB710FU · UEFI 多系统引导";
  UINT32        BrandW = MeasureText (Brand, FONT_TITLE);
  UINT32        SubW   = MeasureText (Sub, FONT_SMALL);
  UINT32        TextW  = (BrandW > SubW) ? BrandW : SubW;
  INT32         EmblemR = 76;
  INT32         Gap     = 42;
  INT32         TotalW  = EmblemR * 2 + Gap + (INT32)TextW;
  INT32         StartX  = ((INT32)S->Width - TotalW) / 2;
  INT32         CenterY = 258;
  INT32         TextX   = StartX + EmblemR * 2 + Gap;

  DrawHeroEmblem (S, StartX + EmblemR, CenterY, EmblemR);
  DrawTextAlpha (S, Brand, TextX, CenterY - 56, UI_COLOR_TEXT, 255U, FONT_TITLE);
  DrawTextAlpha (S, Sub, TextX + 2, CenterY + 26, UI_COLOR_SUBTEXT, 220U, FONT_SMALL);
}

STATIC
VOID
DrawTabsInternal (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST TB710FU_UI_STATE    *State
  )
{
  INT32            PillX = ((INT32)S->Width - UI_TAB_TOTAL_W) / 2;
  TB710FU_UI_RECT  Tab0;
  TB710FU_UI_RECT  Tab1;
  BOOLEAN          BackFocused = (State->ActivePage == 1) && (State->SelectedIndex == 6);

  FillRoundedRectAA (S, PillX, UI_TAB_Y, UI_TAB_TOTAL_W, UI_TAB_H, UI_TAB_H / 2, COLOR_TAB_BG, 235U);
  StrokeRoundedRectAA (S, PillX, UI_TAB_Y, UI_TAB_TOTAL_W, UI_TAB_H, UI_TAB_H / 2, 2, COLOR_CARD_BORDER, 200U);

  UiGetTabRect (S, 0, &Tab0);
  UiGetTabRect (S, 1, &Tab1);

  if (State->ActivePage == 0) {
    FillRoundedRectAA (S, Tab0.X, Tab0.Y, Tab0.W, Tab0.H, Tab0.H / 2, COLOR_TAB_ACTIVE, 255U);
    StrokeRoundedRectAA (S, Tab0.X, Tab0.Y, Tab0.W, Tab0.H, Tab0.H / 2, 2, UI_COLOR_ACCENT, 190U);
    DrawTextCentered (S, L"启动菜单", Tab0.X + Tab0.W / 2, Tab0.Y + 6, UI_COLOR_TEXT, FONT_SMALL);
    DrawTextCentered (S, L"高级工具", Tab1.X + Tab1.W / 2, Tab1.Y + 6, UI_COLOR_SUBTEXT, FONT_SMALL);
  } else {
    if (BackFocused) {
      DrawCardGlow (S, Tab0.X, Tab0.Y, Tab0.W, Tab0.H, Tab0.H / 2, 8, UI_COLOR_ACCENT, 70U);
      FillRoundedRectAA (S, Tab0.X, Tab0.Y, Tab0.W, Tab0.H, Tab0.H / 2, COLOR_CARD_BG_HOT, 255U);
      StrokeRoundedRectAA (S, Tab0.X, Tab0.Y, Tab0.W, Tab0.H, Tab0.H / 2, 2, UI_COLOR_ACCENT, 255U);
    }
    FillRoundedRectAA (S, Tab1.X, Tab1.Y, Tab1.W, Tab1.H, Tab1.H / 2, COLOR_TAB_ACTIVE, 255U);
    StrokeRoundedRectAA (S, Tab1.X, Tab1.Y, Tab1.W, Tab1.H, Tab1.H / 2, 2, UI_COLOR_ACCENT, 190U);
    DrawTextCentered (S, BackFocused ? L"返回启动菜单" : L"启动菜单", Tab0.X + Tab0.W / 2, Tab0.Y + 6,
                      BackFocused ? UI_COLOR_TEXT : UI_COLOR_SUBTEXT, FONT_SMALL);
    DrawTextCentered (S, L"高级工具", Tab1.X + Tab1.W / 2, Tab1.Y + 6, UI_COLOR_TEXT, FONT_SMALL);
  }
}

STATIC
VOID
DrawCardInternal (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST TB710FU_UI_STATE    *State,
  IN UINTN                     Index
  )
{
  TB710FU_UI_RECT         R;
  CONST TB710FU_UI_CARD   *Card;
  BOOLEAN                 Hot;
  UINT32                  CardBg;
  UINT32                  BorderColor;
  UINT32                  IconColor;
  UINT32                  TitleColor;
  UINT32                  SubColor;
  UINT32                  DotColor;
  INT32                   Cx;
  UINT32                  SubW;
  INT32                   SubX;
  INT32                   SubY;

  if (Index >= 6U) {
    return;
  }

  UiGetCardRect (S, Index, &R);
  Card = &State->Cards[Index];
  Hot  = (State->SelectedIndex == Index);

  if (Hot) {
    CardBg      = COLOR_CARD_BG_HOT;
    BorderColor = UI_COLOR_ACCENT;
  } else if (Card->Available) {
    CardBg      = COLOR_CARD_BG;
    BorderColor = COLOR_CARD_BORDER;
  } else {
    CardBg      = COLOR_CARD_BG_DIM;
    BorderColor = COLOR_CARD_BORDER_DIM;
  }

  if (Hot) {
    DrawCardGlow (S, R.X, R.Y, R.W, R.H, UI_CARD_RADIUS, 12, UI_COLOR_ACCENT, 85U);
  }

  // 卡片圆角底面
  FillRoundedRectAA (S, R.X, R.Y, R.W, R.H, UI_CARD_RADIUS, CardBg, 255U);

  // 顶部 1px 细腻玻璃高光线
  DimRect (S, R.X + UI_CARD_RADIUS, R.Y + 2, R.W - UI_CARD_RADIUS * 2, 2,
           Hot ? UI_COLOR_ACCENT_SOFT : COLOR_CARD_HILITE, Hot ? 80U : 110U);

  // 圆角边框
  StrokeRoundedRectAA (S, R.X, R.Y, R.W, R.H, UI_CARD_RADIUS, Hot ? 3 : 2, BorderColor, 255U);

  IconColor  = Card->Available ? Card->IconColor : BlendRgb (Card->IconColor, UI_COLOR_MUTED, 155U);
  TitleColor = Card->Available ? UI_COLOR_TEXT : UI_COLOR_SUBTEXT;

  switch (Card->Tone) {
    case UI_STATUS_READY:
      DotColor = UI_COLOR_OK;
      SubColor = Hot ? 0x00CBD7E6U : UI_COLOR_SUBTEXT;
      break;
    case UI_STATUS_WARN:
      DotColor = UI_COLOR_WARN;
      SubColor = UI_COLOR_WARN;
      break;
    case UI_STATUS_DANGER:
      DotColor = UI_COLOR_DANGER;
      SubColor = UI_COLOR_DANGER;
      break;
    default:
      DotColor = UI_COLOR_MUTED;
      SubColor = UI_COLOR_MUTED;
      break;
  }

  Cx = R.X + R.W / 2;

  // 居中矢量图标
  DrawCardIcon (S, Card->Icon, Cx, R.Y + 132, IconColor, CardBg);

  // 居中标题
  DrawTextCentered (S, Card->Title, Cx, R.Y + 224, TitleColor, FONT_BODY);

  // 居中状态副标题（带语义小圆点）
  SubW = MeasureText (Card->Subtitle, FONT_SMALL);
  SubX = Cx - (INT32)((SubW + 24U) / 2U);
  SubY = R.Y + 318;
  FillCircleAA (S, SubX + 6, SubY + 21, 1280, DotColor, Card->Available ? 240U : 130U);
  DrawTextAlpha (S, Card->Subtitle, SubX + 24, SubY, SubColor, 255U, FONT_SMALL);
}

STATIC
VOID
DrawFooterInternal (
  IN CONST TB710FU_UI_SURFACE  *S
  )
{
  INT32  Cx = (INT32)(S->Width / 2U);

  DrawTextCentered (S, L"机型", Cx, (INT32)S->Height - 310, UI_COLOR_MUTED, FONT_SMALL);
  DrawTextCentered (S, L"TB710FU · SM8650Q-AB", Cx, (INT32)S->Height - 262, UI_COLOR_TEXT, FONT_BODY);
  DrawTextCentered (
    S,
    L"音量上/下 切换选择   ·   电源键 确认   ·   触屏 单击选中 / 再次点击执行",
    Cx,
    (INT32)S->Height - 122,
    UI_COLOR_MUTED,
    FONT_SMALL
    );
}

//
// ------------------------- 公开渲染 API -------------------------
//
VOID
UiRenderFull (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State
  )
{
  UINTN  Index;

  FillBackgroundRect (Surface, 0, 0, (INT32)Surface->Width, (INT32)Surface->Height);
  DrawTopBarInternal (Surface, State);
  DrawHeroHeaderInternal (Surface);
  DrawTabsInternal (Surface, State);
  for (Index = 0; Index < 6U; Index++) {
    DrawCardInternal (Surface, State, Index);
  }
  DrawFooterInternal (Surface);
  BlitRect (Surface, 0, 0, (INT32)Surface->Width, (INT32)Surface->Height);
}

// Linux tb-charger-ui v2 配色与闪电多边形（§475，用户要求 UEFI 充电样式与之统一）
#define CHG_COL_BG        0x0002060CU
#define CHG_COL_WHITE     0x00F2F5FAU
#define CHG_COL_SUBTEXT   0x008E99A8U
#define CHG_COL_TRACK     0x0018202BU
#define CHG_COL_TRACK_EDGE 0x00243040U
#define CHG_COL_GREEN     0x0000E676U
#define CHG_COL_GREEN_HI  0x0069F0AEU
#define CHG_COL_AMBER     0x00FFB300U
#define CHG_COL_AMBER_HI  0x00FFE082U
#define CHG_COL_RED       0x00FF5252U
#define CHG_COL_RED_HI    0x00FF8A80U
#define CHG_COL_GLOW      0x008CF0C0U   /* soft mint gloss: between green HiColor and white */

STATIC CONST INT32  mBoltX[7] = { 615, 243, 481, 385, 757, 519, 615 };
STATIC CONST INT32  mBoltY[7] = {   0, 573, 573, 1000, 427, 427,   0 };

/* Linux aa_polygon(): even-odd fill with 4x4 supersampling, Q8 vertices */
STATIC
VOID
DrawBoltAA (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Top,
  IN INT32                     Hgt,
  IN UINT32                    Color
  )
{
  INT32  Vx[7];
  INT32  Vy[7];
  INT32  Xmin = 100000000;
  INT32  Xmax = -100000000;
  INT32  Ymin = 100000000;
  INT32  Ymax = -100000000;
  INT32  X;
  INT32  Y;
  INT32  K;

  if (Hgt <= 0) {
    return;
  }
  for (K = 0; K < 7; K++) {
    Vx[K] = (Cx + (mBoltX[K] - 500) * Hgt * 74 / 100000) * 256;
    Vy[K] = (Top + mBoltY[K] * Hgt / 1000) * 256;
    if (Vx[K] < Xmin) Xmin = Vx[K];
    if (Vx[K] > Xmax) Xmax = Vx[K];
    if (Vy[K] < Ymin) Ymin = Vy[K];
    if (Vy[K] > Ymax) Ymax = Vy[K];
  }
  Xmin = (Xmin >> 8) - 1;
  Xmax = (Xmax >> 8) + 1;
  Ymin = (Ymin >> 8) - 1;
  Ymax = (Ymax >> 8) + 1;

  for (Y = Ymin; Y <= Ymax; Y++) {
    for (X = Xmin; X <= Xmax; X++) {
      UINT32  Hits = 0;
      INT32   Sy;
      INT32   Sx;

      for (Sy = 0; Sy < 4; Sy++) {
        INT32  Py = Y * 256 + Sy * 64 + 32;
        for (Sx = 0; Sx < 4; Sx++) {
          INT32  Px = X * 256 + Sx * 64 + 32;
          BOOLEAN Inside = FALSE;

          for (K = 0; K < 6; K++) {
            INT32  X0 = Vx[K];
            INT32  Y0 = Vy[K];
            INT32  X1 = Vx[K + 1];
            INT32  Y1 = Vy[K + 1];
            if (((Y0 > Py) != (Y1 > Py)) &&
                (Px < X0 + (INT32)(((INT64)(Py - Y0) * (X1 - X0)) / (Y1 - Y0))))
            {
              Inside = !Inside;
            }
          }
          if (Inside) {
            Hits++;
          }
        }
      }
      if (Hits > 0U) {
        BlendPixel (S, X, Y, Color, Hits * 16U);
      }
    }
  }
}

/* ---- Linux tb-charger-ui analytic SDF AA primitives (integer Q8/Q16) ----
 * Distances are Q8 (256 = 1 pixel), unit vectors Q16 (65536 = 1.0).
 * Equivalent to aa_arc / aa_arc_glow / aa_disc / edge_cov in
 * charger/src/tb-charger-ui.c: edge_cov(d)=(0.5-d)*255 for d in [-0.5,0.5]. */
#define CHG_TAU_DEG   360
#define CHG_STEP_DEG  260          /* 2.6 deg per sub-segment, as in Linux */
#define CHG_STEP_COS  65468        /* 65536 * cos(2.6 deg) */
#define CHG_STEP_SIN  2970         /* 65536 * sin(2.6 deg) */

STATIC
UINT32
ChgEdgeCov (
  IN INT32  D
  )
{
  INT32  C = 128 - D;              /* D=0 -> 128 (0.5px), D=-128 -> 256, D=128 -> 0 */

  if (C <= 0) {
    return 0U;
  }
  return (C >= 256) ? 255U : (UINT32)C;
}

STATIC
INT32
ChgSqrtQ8 (
  IN INT64  V
  )
{
  return (INT32)ISqrt64 ((UINT64)V);
}

STATIC
VOID
ChgAaDisc (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     R,
  IN UINT32                    Rgb
  )
{
  INT32  Rq = R * 256;
  INT32  Ht = Rq;
  INT32  X0 = Cx - R - 2;
  INT32  X1 = Cx + R + 2;
  INT32  Y0 = Cy - R - 2;
  INT32  Y1 = Cy + R + 2;
  INT32  X;
  INT32  Y;

  for (Y = Y0; Y <= Y1; Y++) {
    INT64  Dy = ((INT64)Y + 512LL - (INT64)Cy * 256LL);
    for (X = X0; X <= X1; X++) {
      INT64  Dx = ((INT64)X + 512LL - (INT64)Cx * 256LL);
      INT32  D = ChgSqrtQ8 (Dx * Dx + Dy * Dy) - Ht;
      UINT32 Cov = ChgEdgeCov (D);

      if (Cov > 0U) {
        BlendPixel (S, X, Y, Rgb, Cov);
      }
    }
  }
}

/* Unit vector at screen angle Deg (0.5 deg fine rotation from 12 o'clock) */
STATIC
VOID
ChgUnitVecAtDeg (
  IN INT32   Deg,
  OUT INT32 *Ux,
  OUT INT32 *Uy
  )
{
  INT32  X = 0;
  INT32  Y = -65536;
  INT32  Steps = (Deg + 90) * 2;
  INT32  K;

  if (Steps < 0) {
    Steps = 0;
  }
  for (K = 0; K < Steps; K++) {
    INT32  Nx = (INT32)(((INT64)X * 65534LL - (INT64)Y * 572LL) >> 16);
    INT32  Ny = (INT32)(((INT64)X * 572LL + (INT64)Y * 65534LL) >> 16);
    X = Nx;
    Y = Ny;
  }
  *Ux = X;
  *Uy = Y;
}

/* Segment-free analytic SDF arc: one global half-plane test for the entire
 * arc plus round end caps only at the two true endpoints. Eliminates all
 * segment seams / inner-ring green dots. */
STATIC
VOID
ChgAaArc (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     R,
  IN INT32                     Thick,
  IN INT32                     Deg0,
  IN INT32                     Deg1,
  IN UINT32                    Rgb
  )
{
  INT32  Span = Deg1 - Deg0;
  INT32  Ht = (Thick * 256) / 2;
  INT32  Rq = R * 256;
  INT32  Rmin = Rq - Ht - 512;
  INT32  Rmax = Rq + Ht + 512;
  INT32  Bound = (Rmax + 255) / 256 + 1;
  INT32  X0 = Cx - Bound;
  INT32  X1 = Cx + Bound;
  INT32  Y0 = Cy - Bound;
  INT32  Y1 = Cy + Bound;
  INT32  Ux0, Uy0, Ux1, Uy1;
  INT32  Ex0, Ey0, Ex1, Ey1;
  INT32  X;
  INT32  Y;

  if (Span <= 0) {
    return;
  }
  ChgUnitVecAtDeg (Deg0, &Ux0, &Uy0);
  ChgUnitVecAtDeg (Deg1, &Ux1, &Uy1);
  Ex0 = (INT32)(((INT64)Ux0 * Rq) >> 16);
  Ey0 = (INT32)(((INT64)Uy0 * Rq) >> 16);
  Ex1 = (INT32)(((INT64)Ux1 * Rq) >> 16);
  Ey1 = (INT32)(((INT64)Uy1 * Rq) >> 16);

  for (Y = Y0; Y <= Y1; Y++) {
    INT64  Dy = (INT64)Y * 256LL + 128LL - (INT64)Cy * 256LL;
    for (X = X0; X <= X1; X++) {
      INT64  Dx = (INT64)X * 256LL + 128LL - (INT64)Cx * 256LL;
      INT64  R2 = Dx * Dx + Dy * Dy;
      INT64  A, B, C, E;
      INT32  Cross0;
      INT32  Cross1;
      INT32  D0, D1, D;
      UINT32 Cov;

      if ((R2 > (INT64)Rmax * Rmax) || (R2 < (INT64)Rmin * Rmin)) {
        continue;
      }
      Cross0 = (INT32)(((INT64)Ux0 * Dy - (INT64)Uy0 * Dx) >> 16);
      Cross1 = (INT32)((Dx * Uy1 - Dy * Ux1) >> 16);

      A = Ex0 - Dx; B = Ey0 - Dy;
      C = Ex1 - Dx; E = Ey1 - Dy;
      D0 = ChgSqrtQ8 (A * A + B * B) - Ht;
      D1 = ChgSqrtQ8 (C * C + E * E) - Ht;
      D = (D0 < D1) ? D0 : D1;

      if (Span <= 180) {
        if ((Cross0 >= 0) && (Cross1 >= 0)) {
          INT32  Dr = ChgSqrtQ8 (R2) - Rq;
          Dr = (Dr < 0) ? -Dr : Dr;
          Dr -= Ht;
          if (Dr < D) {
            D = Dr;
          }
        }
      } else {
        if ((Cross0 >= 0) || (Cross1 >= 0)) {
          INT32  Dr = ChgSqrtQ8 (R2) - Rq;
          Dr = (Dr < 0) ? -Dr : Dr;
          Dr -= Ht;
          if (Dr < D) {
            D = Dr;
          }
        }
      }
      Cov = ChgEdgeCov (D);
      if (Cov > 0U) {
        BlendPixel (S, X, Y, Rgb, Cov);
      }
    }
  }
}

/* Linux aa_arc_glow(): bell-shaped (sin^2 ~ 4t(1-t)) highlight along [Deg0,Deg1] */
STATIC
VOID
ChgAaArcGlow (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     R,
  IN INT32                     Thick,
  IN INT32                     Deg0,
  IN INT32                     Deg1,
  IN UINT32                    Rgb
  )
{
  INT32  Span = Deg1 - Deg0;
  INT32  Ht = (Thick * 256) / 2;
  INT32  Rq = R * 256;
  INT32  Rmin = Rq - Ht - 256;
  INT32  Rmax = Rq + Ht + 256;
  INT32  Bound = (Rmax + 255) / 256 + 1;
  INT32  X0 = Cx - Bound;
  INT32  X1 = Cx + Bound;
  INT32  Y0 = Cy - Bound;
  INT32  Y1 = Cy + Bound;
  INT32  Ux0, Uy0, Ux1, Uy1;
  INT32  X;
  INT32  Y;

  if (Span <= 2) {
    return;
  }
  ChgUnitVecAtDeg (Deg0, &Ux0, &Uy0);
  ChgUnitVecAtDeg (Deg1, &Ux1, &Uy1);

  for (Y = Y0; Y <= Y1; Y++) {
    INT64  Dy = (INT64)Y * 256LL + 128LL - (INT64)Cy * 256LL;
    for (X = X0; X <= X1; X++) {
      INT64  Dx = (INT64)X * 256LL + 128LL - (INT64)Cx * 256LL;
      INT64  R2 = Dx * Dx + Dy * Dy;
      INT32  Cross0;
      INT32  Cross1;
      INT32  D;
      UINT32 Cov;
      UINT32 T256;
      UINT32 Bell;

      if ((R2 > (INT64)Rmax * Rmax) || (R2 < (INT64)Rmin * Rmin)) {
        continue;
      }
      Cross0 = (INT32)(((INT64)Ux0 * Dy - (INT64)Uy0 * Dx) >> 16);
      Cross1 = (INT32)((Dx * Uy1 - Dy * Ux1) >> 16);
      if ((Cross0 < 0) || (Cross1 < 0)) {
        continue;
      }
      D = ChgSqrtQ8 (R2) - Rq;
      D = (D < 0) ? -D : D;
      D -= Ht;
      Cov = ChgEdgeCov (D);
      if (Cov == 0U) {
        continue;
      }
      /* Single global bell across the whole gloss arc: t = Cross0/(Cross0+Cross1) */
      T256 = (UINT32)((Cross0 * 256) / (Cross0 + Cross1 + 1));
      if (T256 > 256U) {
        T256 = 256U;
      }
      Bell = (4U * T256 * (256U - T256)) / 256U;
      Cov = (Cov * Bell) / 256U;
      if (Cov > 0U) {
        BlendPixel (S, X, Y, Rgb, Cov);
      }
    }
  }
}

/* ---- Linux SDF font (tb_font_sdf.h) in fixed-point Q16 ---- */
STATIC
CONST struct tb_font_glyph *
ChgFindGlyph (
  IN CHAR8  Ch
  )
{
  INT32  Idx;

  for (Idx = 0; Idx < TB_FONT_NGLYPH; Idx++) {
    if (tb_font_glyphs[Idx].ch == Ch) {
      return &tb_font_glyphs[Idx];
    }
  }
  return NULL;
}

STATIC
INT32
ChgGlyphCov (
  IN CONST struct tb_font_glyph  *G,
  IN INT32                       Uq16,
  IN INT32                       Vq16
  )
{
  INT32              X = Uq16 * G->w - 32768;
  INT32              Y = Vq16 * G->h - 32768;
  INT32              X0 = X >> 16;
  INT32              Y0 = Y >> 16;
  INT32              Fx = X & 0xFFFF;
  INT32              Fy = Y & 0xFFFF;
  CONST UINT8       *Row = tb_font_atlas + G->off;
  INT32              S00, S10, S01, S11, S;

  if (X0 < 0) X0 = 0;
  if (Y0 < 0) Y0 = 0;
  if (X0 >= G->w - 1) X0 = G->w - 2;
  if (Y0 >= G->h - 1) Y0 = G->h - 2;
  S00 = Row[(UINTN)Y0 * G->w + X0];
  S10 = Row[(UINTN)Y0 * G->w + X0 + 1];
  S01 = Row[(UINTN)(Y0 + 1) * G->w + X0];
  S11 = Row[(UINTN)(Y0 + 1) * G->w + X0 + 1];
  S = (INT32)((((INT64)(S00 * (65536 - Fx) + S10 * Fx) * (65536 - Fy)) +
               ((INT64)(S01 * (65536 - Fx) + S11 * Fx) * Fy)) >> 16);
  /* Return signed distance in Q16 source pixels: (S-128*65536)/127*spread*65536 */
  return (INT32)(((INT64)(S - 128 * 65536) * TB_FONT_SPREAD) / 127);
}

STATIC
VOID
ChgAaText (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN CONST CHAR8               *Text,
  IN INT32                     CenterX,
  IN INT32                     InkTop,
  IN INT32                     DigitH,
  IN UINT32                    Rgb
  )
{
  INT32  ScaleQ16 = (DigitH << 16) / TB_FONT_REF_H;
  INT32  AnchorQ16 = (InkTop << 16) - TB_FONT_REF_TOP * ScaleQ16;
  INT32  TotalQ16 = 0;
  INT32  CursorQ16;
  CONST CHAR8  *P;

  for (P = Text; *P != '\0'; P++) {
    CONST struct tb_font_glyph  *G = ChgFindGlyph (*P);

    if (G != NULL) {
      TotalQ16 += G->adv * ScaleQ16;
    }
  }
  CursorQ16 = (CenterX << 16) - TotalQ16 / 2;

  for (P = Text; *P != '\0'; P++) {
    CONST struct tb_font_glyph  *G = ChgFindGlyph (*P);
    INT32  Oxq16, Oyq16, Wq16, Hq16;
    INT32  Xa, Xb, Ya, Yb;
    INT32  Py;

    if (G == NULL) {
      continue;
    }
    Oxq16 = CursorQ16 + G->ox * ScaleQ16;
    Oyq16 = AnchorQ16 + G->oy * ScaleQ16;
    Wq16  = G->w * ScaleQ16;
    Hq16  = G->h * ScaleQ16;
    Xa = (Oxq16 + 65535) / 65536;
    Xb = (Oxq16 + Wq16) / 65536 + 1;
    Ya = (Oyq16 + 65535) / 65536;
    Yb = (Oyq16 + Hq16) / 65536 + 1;

    for (Py = Ya; Py < Yb; Py++) {
      INT32  Vq16 = (INT32)((((INT64)Py * 65536LL + 32768LL - Oyq16) * 65536LL) / Hq16);
      INT32  Px;
      if ((Vq16 < 0) || (Vq16 > 65536)) {
        continue;
      }
      for (Px = Xa; Px < Xb; Px++) {
        INT32  Uq16 = (INT32)((((INT64)Px * 65536LL + 32768LL - Oxq16) * 65536LL) / Wq16);
        INT32  Sd;
        INT32  C;
        if ((Uq16 < 0) || (Uq16 > 65536)) {
          continue;
        }
        Sd = ChgGlyphCov (G, Uq16, Vq16);
        C = (INT32)(((32768LL + ((INT64)Sd * ScaleQ16 >> 16)) * 204LL) >> 16);
        if (C > 0) {
          BlendPixel (S, Px, Py, Rgb, (UINT32)((C > 255) ? 255 : C));
        }
      }
    }
    CursorQ16 += G->adv * ScaleQ16;
  }
}

STATIC
INT32
ChgProgressDeg1 (
  IN UINT32  Percent
  )
{
  return -90 + (INT32)(CHG_TAU_DEG * ((Percent > 100U) ? 100U : Percent) / 100U);
}

/* Static progress arc + bright tip cap (no track, no gloss) */
STATIC
VOID
DrawProgressRing (
  IN CONST TB710FU_UI_SURFACE  *S,
  IN INT32                     Cx,
  IN INT32                     Cy,
  IN INT32                     R,
  IN INT32                     Thick,
  IN UINT32                    Percent,
  IN UINT32                    MainColor,
  IN UINT32                    HiColor
  )
{
  INT32  Deg0 = -90;
  INT32  Deg1 = ChgProgressDeg1 (Percent);

  if (Deg1 > Deg0) {
    INT32  Ux = 0;
    INT32  Uy = -65536;
    INT32  Steps = ((Deg1 + 90) * 100) / CHG_STEP_DEG;
    INT32  K;

    ChgAaArc (S, Cx, Cy, R, Thick, Deg0, Deg1, MainColor);
    for (K = 0; K < Steps; K++) {
      INT32  Nx = (INT32)(((INT64)Ux * CHG_STEP_COS - (INT64)Uy * CHG_STEP_SIN) >> 16);
      INT32  Ny = (INT32)(((INT64)Ux * CHG_STEP_SIN + (INT64)Uy * CHG_STEP_COS) >> 16);
      Ux = Nx;
      Uy = Ny;
    }
    ChgAaDisc (S, Cx + (INT32)(((INT64)Ux * R) >> 16),
               Cy + (INT32)(((INT64)Uy * R) >> 16), (Thick * 72) / 100, HiColor);
  }
}

/* Static-layer cache for the charger ring box: mirrors Linux tb-charger-ui
 * fb.back/fb.cov so animation frames only restore the static layer and blend
 * the gloss arc, leaving digits and power completely stable (no flicker). */
STATIC UINT32  *mChargerStatic = NULL;
STATIC INT32    mChargerStaticX0 = 0;
STATIC INT32    mChargerStaticY0 = 0;
STATIC INT32    mChargerStaticBW = 0;
STATIC INT32    mChargerStaticBH = 0;

VOID
UiRenderCharger (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN UINT32                    Percent,
  IN BOOLEAN                   Charging,
  IN BOOLEAN                   ScreenOn,
  IN UINT32                    PowerMw,
  IN BOOLEAN                   AnimateOnly,
  IN UINT32                    PhaseMs
  )
{
  INT32   W = (INT32)Surface->Width;
  INT32   H = (INT32)Surface->Height;
  INT32   ScaleS = ((W < H) ? W : H) * 35 / 100;   /* UI_SCALE = 0.35 */
  INT32   Cx = W / 2;
  INT32   Cy = H / 2 - H * 35 / 1000;              /* -0.035*0.35*H */
  INT32   RingR = ScaleS * 335 / 1000;
  INT32   RingT = ScaleS * 30 / 1000;
  INT32   DigitH = ScaleS * 133 / 1000;
  INT32   WattH = ScaleS * 62 / 1000;
  INT32   RowY = Cy + DigitH * 62 / 100;
  INT32   Bound = RingR + RingT + 4;
  INT32   X0, Y0, BW, BH;
  CHAR8   Buf[32];
  UINT32  MainColor = CHG_COL_GREEN;
  UINT32  HiColor = CHG_COL_GREEN_HI;
  UINT32  Pct = (Percent > 100U) ? 100U : Percent;

  X0 = Cx - Bound;
  Y0 = Cy - Bound;
  BW = Bound * 2;
  BH = Bound * 2;

  if (!ScreenOn) {
    FillRectSolid (Surface, 0, 0, W, H, 0x00000000U);
    BlitRect (Surface, 0, 0, W, H);
    return;
  }
  if (Pct < 10U) {
    MainColor = CHG_COL_RED;
    HiColor   = CHG_COL_RED_HI;
  } else if (Pct < 20U) {
    MainColor = CHG_COL_AMBER;
    HiColor   = CHG_COL_AMBER_HI;
  }

  if (AnimateOnly) {
    INT32  Row;
    INT32  Deg0 = -90;
    INT32  Deg1 = ChgProgressDeg1 (Pct);

    if ((mChargerStatic == NULL) ||
        (mChargerStaticX0 != X0) || (mChargerStaticY0 != Y0) ||
        (mChargerStaticBW != BW) || (mChargerStaticBH != BH))
    {
      return;
    }
    /* Restore the clean static layer (digits/power never redrawn per frame) */
    for (Row = 0; Row < BH; Row++) {
      CopyMem (Surface->ShadowFb + (UINTN)(Y0 + Row) * Surface->Width + (UINTN)X0,
               mChargerStatic + (UINTN)Row * BW,
               (UINTN)BW * sizeof (UINT32));
    }
    if (Charging && (Pct > 3U) && (Pct < 100U)) {
      INT32  Sweep = Deg1 - Deg0;
      INT32  H1 = Deg0 + (INT32)(((PhaseMs % 2200U) * (UINT32)Sweep) / 2200U) + Sweep / 50;
      INT32  H0 = H1 - (Sweep * 20) / 100;

      if (H1 > Deg1) H1 = Deg1;
      if (H0 < Deg0) H0 = Deg0;
      if (H1 - H0 > 2) {
        ChgAaArcGlow (Surface, Cx, Cy, RingR, (RingT * 130) / 100, H0, H1, CHG_COL_GLOW);
      }
    }
    BlitRect (Surface, X0, Y0, BW, BH);
    return;
  }

  /* Static layer: no grey track, only the filled progress arc + tip.
   * First frame paints the whole screen; subsequent refreshes touch only the
   * 520x520 ring box to avoid full-frame blit tearing on the digits. */
  {
    BOOLEAN  First = (mChargerStatic == NULL);
    INT32    Rx = First ? 0 : X0;
    INT32    Ry = First ? 0 : Y0;
    INT32    Rw = First ? W : BW;
    INT32    Rh = First ? H : BH;

    FillRectSolid (Surface, Rx, Ry, Rw, Rh, CHG_COL_BG);
    DrawProgressRing (Surface, Cx, Cy, RingR, RingT, Pct, MainColor, HiColor);

    AsciiSPrint (Buf, sizeof (Buf), "%d", (INT32)Pct);
    ChgAaText (Surface, Buf, Cx, Cy - DigitH / 2, DigitH, CHG_COL_WHITE);

    if (Charging) {
      /* Bolt: +50% size, shifted 1.5 SDF chars further left from the power text */
      DrawBoltAA (Surface, Cx - 23 * WattH / 8, RowY - WattH / 4, WattH * 3 / 2, MainColor);
    }
    if (PowerMw >= 100U) {
      UINT32  Tenths = (PowerMw + 50U) / 100U;
      AsciiSPrint (Buf, sizeof (Buf), "%d.%dW", (INT32)(Tenths / 10U), (INT32)(Tenths % 10U));
      ChgAaText (Surface, Buf, Cx + WattH / 4, RowY, WattH, CHG_COL_SUBTEXT);
    } else {
      // The SDF atlas has no minus glyph.
      DrawTextCentered (Surface, L"--W", Cx + WattH / 4, RowY, CHG_COL_SUBTEXT, FONT_SMALL);
    }
    BlitRect (Surface, Rx, Ry, Rw, Rh);
  }

  /* Snapshot the ring box as the static cache before blending gloss */
  if ((mChargerStatic == NULL) ||
      (mChargerStaticX0 != X0) || (mChargerStaticY0 != Y0) ||
      (mChargerStaticBW != BW) || (mChargerStaticBH != BH))
  {
    if (mChargerStatic != NULL) {
      FreePool (mChargerStatic);
    }
    mChargerStatic = AllocatePool ((UINTN)BW * (UINTN)BH * sizeof (UINT32));
    mChargerStaticX0 = X0;
    mChargerStaticY0 = Y0;
    mChargerStaticBW = BW;
    mChargerStaticBH = BH;
  }
  if (mChargerStatic != NULL) {
    INT32  Row;
    for (Row = 0; Row < BH; Row++) {
      CopyMem (mChargerStatic + (UINTN)Row * BW,
               Surface->ShadowFb + (UINTN)(Y0 + Row) * Surface->Width + (UINTN)X0,
               (UINTN)BW * sizeof (UINT32));
    }
  }
}

VOID
UiRedrawCard (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State,
  IN UINTN                     Index
  )
{
  TB710FU_UI_RECT  R;

  if (Index >= 6U) {
    return;
  }
  UiGetCardRect (Surface, Index, &R);
  FillBackgroundRect (
    Surface,
    R.X - UI_GLOW_PAD,
    R.Y - UI_GLOW_PAD,
    R.W + UI_GLOW_PAD * 2,
    R.H + UI_GLOW_PAD * 2
    );
  DrawCardInternal (Surface, State, Index);
  BlitRect (
    Surface,
    R.X - UI_GLOW_PAD,
    R.Y - UI_GLOW_PAD,
    R.W + UI_GLOW_PAD * 2,
    R.H + UI_GLOW_PAD * 2
    );
}

VOID
UiRedrawTabs (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State
  )
{
  INT32  PillX = ((INT32)Surface->Width - UI_TAB_TOTAL_W) / 2;

  FillBackgroundRect (Surface, PillX - 14, UI_TAB_Y - 14, UI_TAB_TOTAL_W + 28, UI_TAB_H + 28);
  DrawTabsInternal (Surface, State);
  BlitRect (Surface, PillX - 14, UI_TAB_Y - 14, UI_TAB_TOTAL_W + 28, UI_TAB_H + 28);
}

VOID
UiRedrawTopBar (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST TB710FU_UI_STATE    *State
  )
{
  FillBackgroundRect (Surface, 0, 0, (INT32)Surface->Width, 124);
  DrawTopBarInternal (Surface, State);
  BlitRect (Surface, 0, 0, (INT32)Surface->Width, 124);
}

VOID
UiRenderConfirm (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST CHAR16              *Title,
  IN CONST CHAR16              *Question,
  IN CONST CHAR16              *Detail,
  IN BOOLEAN                   DangerYes,
  IN BOOLEAN                   YesSelected
  )
{
  TB710FU_UI_RECT  Box;
  TB710FU_UI_RECT  BtnNo;
  TB710FU_UI_RECT  BtnYes;
  UINT32           YesAccent = DangerYes ? UI_COLOR_DANGER : UI_COLOR_ACCENT;

  DimRect (Surface, 0, 0, (INT32)Surface->Width, (INT32)Surface->Height, 0x0007090DU, 175U);

  UiGetConfirmBoxRect (Surface, &Box);
  UiGetConfirmButtonRect (Surface, FALSE, &BtnNo);
  UiGetConfirmButtonRect (Surface, TRUE, &BtnYes);

  DrawCardGlow (Surface, Box.X, Box.Y, Box.W, Box.H, 28, 16, UI_COLOR_ACCENT, 55U);
  FillRoundedRectAA (Surface, Box.X, Box.Y, Box.W, Box.H, 28, COLOR_MODAL_BG, 255U);
  StrokeRoundedRectAA (Surface, Box.X, Box.Y, Box.W, Box.H, 28, 3, COLOR_MODAL_BORDER, 255U);

  DrawTextCentered (Surface, Title, Box.X + Box.W / 2, Box.Y + 52, UI_COLOR_WARN, FONT_TITLE);
  DrawTextCentered (Surface, Question, Box.X + Box.W / 2, Box.Y + 178, UI_COLOR_TEXT, FONT_BODY);
  DrawTextCentered (Surface, Detail, Box.X + Box.W / 2, Box.Y + 258, UI_COLOR_SUBTEXT, FONT_SMALL);

  // 取消按钮
  if (!YesSelected) {
    DrawCardGlow (Surface, BtnNo.X, BtnNo.Y, BtnNo.W, BtnNo.H, 20, 8, UI_COLOR_ACCENT, 75U);
    FillRoundedRectAA (Surface, BtnNo.X, BtnNo.Y, BtnNo.W, BtnNo.H, 20, COLOR_CARD_BG_HOT, 255U);
    StrokeRoundedRectAA (Surface, BtnNo.X, BtnNo.Y, BtnNo.W, BtnNo.H, 20, 3, UI_COLOR_ACCENT, 255U);
    DrawTextCentered (Surface, L"取消返回", BtnNo.X + BtnNo.W / 2, BtnNo.Y + 19, UI_COLOR_TEXT, FONT_BODY);
  } else {
    FillRoundedRectAA (Surface, BtnNo.X, BtnNo.Y, BtnNo.W, BtnNo.H, 20, COLOR_BTN_IDLE, 255U);
    StrokeRoundedRectAA (Surface, BtnNo.X, BtnNo.Y, BtnNo.W, BtnNo.H, 20, 2, COLOR_CARD_BORDER, 255U);
    DrawTextCentered (Surface, L"取消返回", BtnNo.X + BtnNo.W / 2, BtnNo.Y + 19, UI_COLOR_SUBTEXT, FONT_BODY);
  }

  // 确认按钮
  if (YesSelected) {
    DrawCardGlow (Surface, BtnYes.X, BtnYes.Y, BtnYes.W, BtnYes.H, 20, 8, YesAccent, 85U);
    FillRoundedRectAA (Surface, BtnYes.X, BtnYes.Y, BtnYes.W, BtnYes.H, 20, YesAccent, 255U);
    DrawTextCentered (Surface, L"确认执行", BtnYes.X + BtnYes.W / 2, BtnYes.Y + 19, UI_COLOR_TEXT, FONT_BODY);
  } else {
    FillRoundedRectAA (Surface, BtnYes.X, BtnYes.Y, BtnYes.W, BtnYes.H, 20, COLOR_BTN_IDLE, 255U);
    StrokeRoundedRectAA (Surface, BtnYes.X, BtnYes.Y, BtnYes.W, BtnYes.H, 20, 2, COLOR_CARD_BORDER, 255U);
    DrawTextCentered (Surface, L"确认执行", BtnYes.X + BtnYes.W / 2, BtnYes.Y + 19, UI_COLOR_SUBTEXT, FONT_BODY);
  }

  BlitRect (Surface, 0, 0, (INT32)Surface->Width, (INT32)Surface->Height);
}

VOID
UiRenderInfoModal (
  IN CONST TB710FU_UI_SURFACE   *Surface,
  IN CONST CHAR16               *Title,
  IN CONST TB710FU_UI_INFO_ROW  *Rows,
  IN UINTN                      RowCount,
  IN CONST CHAR16               *FooterHint
  )
{
  INT32  BoxW = 1660;
  INT32  BoxH = 330 + (INT32)RowCount * 74;
  INT32  BoxX;
  INT32  BoxY;
  UINTN  Idx;
  INT32  Y;

  if (BoxH > (INT32)Surface->Height - 160) {
    BoxH = (INT32)Surface->Height - 160;
  }
  BoxX = ((INT32)Surface->Width - BoxW) / 2;
  BoxY = ((INT32)Surface->Height - BoxH) / 2;

  DimRect (Surface, 0, 0, (INT32)Surface->Width, (INT32)Surface->Height, 0x0007090DU, 175U);
  DrawCardGlow (Surface, BoxX, BoxY, BoxW, BoxH, 28, 16, UI_COLOR_ACCENT, 55U);
  FillRoundedRectAA (Surface, BoxX, BoxY, BoxW, BoxH, 28, COLOR_MODAL_BG, 255U);
  StrokeRoundedRectAA (Surface, BoxX, BoxY, BoxW, BoxH, 28, 3, COLOR_MODAL_BORDER, 255U);

  DrawTextCentered (Surface, Title, BoxX + BoxW / 2, BoxY + 46, UI_COLOR_TEXT, FONT_TITLE);
  FillRectSolid (Surface, BoxX + 72, BoxY + 146, BoxW - 144, 2, COLOR_CARD_BORDER);

  Y = BoxY + 186;
  for (Idx = 0; (Idx < RowCount) && (Y + 68 < BoxY + BoxH - 120); Idx++) {
    if ((Idx & 1U) == 0U) {
      FillRoundedRectAA (Surface, BoxX + 64, Y - 10, BoxW - 128, 66, 12, 0x001E2531U, 180U);
    }
    DrawTextAlpha (Surface, Rows[Idx].Label, BoxX + 94, Y + 4, UI_COLOR_SUBTEXT, 255U, FONT_SMALL);
    DrawTextAlpha (Surface, Rows[Idx].Value, BoxX + 460, Y + 4, Rows[Idx].ValueColor, 255U, FONT_SMALL);
    Y += 74;
  }

  FillRectSolid (Surface, BoxX + 72, BoxY + BoxH - 118, BoxW - 144, 2, COLOR_CARD_BORDER);
  DrawTextCentered (Surface, FooterHint, BoxX + BoxW / 2, BoxY + BoxH - 86, UI_COLOR_ACCENT_SOFT, FONT_SMALL);

  BlitRect (Surface, 0, 0, (INT32)Surface->Width, (INT32)Surface->Height);
}

VOID
UiRenderToast (
  IN CONST TB710FU_UI_SURFACE  *Surface,
  IN CONST CHAR16              *Text,
  IN UINT32                    AccentColor
  )
{
  UINT32  TextW = MeasureText (Text, FONT_BODY);
  INT32   BoxW  = (INT32)TextW + 140;
  INT32   BoxH  = 104;
  INT32   BoxX;
  INT32   BoxY;

  if (BoxW > (INT32)Surface->Width - 160) {
    BoxW = (INT32)Surface->Width - 160;
  }
  BoxX = ((INT32)Surface->Width - BoxW) / 2;
  BoxY = (INT32)Surface->Height - 430;

  DrawCardGlow (Surface, BoxX, BoxY, BoxW, BoxH, 24, 12, AccentColor, 75U);
  FillRoundedRectAA (Surface, BoxX, BoxY, BoxW, BoxH, 24, COLOR_MODAL_BG, 255U);
  StrokeRoundedRectAA (Surface, BoxX, BoxY, BoxW, BoxH, 24, 3, AccentColor, 255U);
  FillCircleAA (Surface, BoxX + 44, BoxY + BoxH / 2, 1792, AccentColor, 255U);
  DrawTextAlpha (Surface, Text, BoxX + 76, BoxY + 24, UI_COLOR_TEXT, 255U, FONT_BODY);

  BlitRect (Surface, BoxX - 16, BoxY - 16, BoxW + 32, BoxH + 32);
}
