// LibreSprite | Copyright (C) 2026  LibreSprite contributors
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/document.h"
#include "app/file/file.h"
#include "app/file/file_format.h"
#include "base/file_handle.h"
#include "doc/doc.h"

#include <cstdio>
#include <vector>

namespace app {

using namespace base;

namespace {

struct PixelRGBA {
  uint8_t r;
  uint8_t g;
  uint8_t b;
  uint8_t a;

  bool operator==(const PixelRGBA& o) const {
    return r == o.r && g == o.g && b == o.b && a == o.a;
  }
};

} // anonymous namespace

class SvgFormat : public FileFormat {
  const char* onGetName() const override { return "svg"; }
  const char* onGetExtensions() const override { return "svg"; }
  int onGetFlags() const override {
    return
      FILE_SUPPORT_SAVE |
      FILE_SUPPORT_RGB |
      FILE_SUPPORT_RGBA |
      FILE_SUPPORT_GRAY |
      FILE_SUPPORT_GRAYA |
      FILE_SUPPORT_INDEXED |
      FILE_SUPPORT_SEQUENCES |
      FILE_SUPPORT_PALETTE_WITH_ALPHA;
  }

  bool onLoad(FileOp* fop) override { return false; }
  bool onSave(FileOp* fop) override;
};

static FileFormat::Regular<SvgFormat> ff{"svg"};

bool SvgFormat::onSave(FileOp* fop)
{
  const Image* image = fop->sequenceImage();
  if (!image) {
    fop->setError("No image to save as SVG.\n");
    return false;
  }

  const int width = image->width();
  const int height = image->height();
  const Sprite* sprite = fop->document()->sprite();
  const bool hasAlpha = sprite->needAlpha();

  // Build RGBA palette lookup for indexed images.
  std::vector<PixelRGBA> palette;
  if (image->pixelFormat() == IMAGE_INDEXED) {
    int palSize = fop->sequenceGetNColors();
    if (palSize < 1)
      palSize = 1;
    palette.resize(palSize);

    int maskEntry = -1;
    if (sprite->backgroundLayer() == nullptr ||
        !sprite->backgroundLayer()->isVisible()) {
      maskEntry = sprite->transparentColor();
    }

    for (int i = 0; i < palSize; ++i) {
      int r = 0, g = 0, b = 0, a = 255;
      fop->sequenceGetColor(i, &r, &g, &b);
      fop->sequenceGetAlpha(i, &a);
      palette[i] = {
        static_cast<uint8_t>(r),
        static_cast<uint8_t>(g),
        static_cast<uint8_t>(b),
        static_cast<uint8_t>(i == maskEntry ? 0 : a)
      };
    }
  }

  auto getPixelRGBA = [&](int x, int y) -> PixelRGBA {
    switch (image->pixelFormat()) {
      case IMAGE_RGB: {
        uint32_t c = *reinterpret_cast<const uint32_t*>(image->getPixelAddress(x, y));
        return {
          static_cast<uint8_t>(rgba_getr(c)),
          static_cast<uint8_t>(rgba_getg(c)),
          static_cast<uint8_t>(rgba_getb(c)),
          static_cast<uint8_t>(hasAlpha ? rgba_geta(c) : 255)
        };
      }
      case IMAGE_GRAYSCALE: {
        uint16_t c = *reinterpret_cast<const uint16_t*>(image->getPixelAddress(x, y));
        uint8_t v = static_cast<uint8_t>(graya_getv(c));
        uint8_t a = static_cast<uint8_t>(hasAlpha ? graya_geta(c) : 255);
        return { v, v, v, a };
      }
      case IMAGE_INDEXED: {
        uint8_t idx = *reinterpret_cast<const uint8_t*>(image->getPixelAddress(x, y));
        if (idx < palette.size())
          return palette[idx];
        return { 0, 0, 0, 0 };
      }
      default:
        return { 0, 0, 0, 0 };
    }
  };

  FileHandle handle(open_file_with_exception(fop->filename(), "wb"));
  FILE* fp = handle.get();

  std::fprintf(
    fp,
    "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n"
    "<svg version=\"1.1\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\" "
    "xmlns=\"http://www.w3.org/2000/svg\" shape-rendering=\"crispEdges\">\n",
    width, height, width, height);

  for (int y = 0; y < height; ++y) {
    if (fop->isStop())
      break;

    int x = 0;
    while (x < width) {
      PixelRGBA px = getPixelRGBA(x, y);
      if (px.a == 0) {
        ++x;
        continue;
      }

      int startX = x;
      ++x;
      while (x < width && getPixelRGBA(x, y) == px) {
        ++x;
      }
      int runWidth = x - startX;

      if (px.a == 255) {
        std::fprintf(
          fp,
          "  <rect x=\"%d\" y=\"%d\" width=\"%d\" height=\"1\" fill=\"#%02x%02x%02x\" />\n",
          startX, y, runWidth, px.r, px.g, px.b);
      }
      else {
        int opacityMillis = (static_cast<int>(px.a) * 1000 + 127) / 255;
        std::fprintf(
          fp,
          "  <rect x=\"%d\" y=\"%d\" width=\"%d\" height=\"1\" fill=\"#%02x%02x%02x\" fill-opacity=\"0.%03d\" />\n",
          startX, y, runWidth, px.r, px.g, px.b, opacityMillis);
      }
    }

    fop->setProgress(static_cast<double>(y + 1) / static_cast<double>(height));
  }

  std::fprintf(fp, "</svg>\n");

  if (std::ferror(fp)) {
    fop->setError("Error writing SVG file.\n");
    return false;
  }

  return true;
}

} // namespace app
