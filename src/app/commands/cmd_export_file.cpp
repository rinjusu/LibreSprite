// LibreSprite | Copyright (C) 2026  LibreSprite contributors
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License version 2 as
// published by the Free Software Foundation.

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include "app/app.h"
#include "app/commands/command.h"
#include "app/commands/commands.h"
#include "app/console.h"
#include "app/context.h"
#include "app/context_access.h"
#include "app/document.h"
#include "app/file/file.h"
#include "app/file_selector.h"
#include "app/job.h"
#include "app/modules/editors.h"
#include "app/pref/preferences.h"
#include "app/recent_files.h"
#include "app/ui/editor/editor.h"
#include "app/ui/status_bar.h"
#include "app/ui/timeline.h"
#include "base/bind.h"
#include "base/fs.h"
#include "base/path.h"
#include "base/string.h"
#include "doc/algorithm/resize_image.h"
#include "doc/algorithm/shrink_bounds.h"
#include "doc/cel.h"
#include "doc/frame_tag.h"
#include "doc/image.h"
#include "doc/layer.h"
#include "doc/mask.h"
#include "doc/palette.h"
#include "doc/primitives.h"
#include "doc/sprite.h"
#include "render/render.h"
#include "ui/ui.h"

#include "export_file.xml.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

namespace app {

using namespace doc;
using namespace ui;

namespace {

enum class ExportArea {
  Canvas = 0,
  TrimTransparent = 1,
  Selection = 2,
};

enum class ExportAniDir {
  Forward = 0,
  Reverse = 1,
  PingPong = 2,
};

const char* kQuickFormats[] = {
  "png", "svg", "gif", "webp", "bmp", "qoi", "jpg", "ase"
};

class ExportFileJob : public Job, public IFileOpProgress {
public:
  ExportFileJob(FileOp* fop)
    : Job("Exporting file")
    , m_fop(fop)
  {
  }

  void showProgressWindow() {
    startJob();
    if (isCanceled())
      m_fop->stop();
    waitJob();
  }

private:
  void onJob() override {
    try {
      m_fop->operate(this);
    }
    catch (const std::exception& e) {
      m_fop->setError("Error exporting file:\n%s", e.what());
    }
    m_fop->done();
  }

  void ackFileOpProgress(double progress) override {
    jobProgress(progress);
  }

  FileOp* m_fop;
};

class LayerListItem : public ListItem {
public:
  LayerListItem(const Layer* layer)
    : ListItem(layer->name())
    , m_layer(layer) { }
  const Layer* layer() const { return m_layer; }
private:
  const Layer* m_layer;
};

class TagListItem : public ListItem {
public:
  TagListItem(const FrameTag* tag)
    : ListItem(tag->name())
    , m_tag(tag) { }
  const FrameTag* tag() const { return m_tag; }
private:
  const FrameTag* m_tag;
};

std::string replace_extension(const std::string& path, const std::string& newExt)
{
  std::string dir = base::get_file_path(path);
  std::string title = base::get_file_title(path);
  if (title.empty())
    title = "sprite";
  std::string fname = title + "." + newExt;
  return dir.empty() ? fname : base::join_path(dir, fname);
}

bool is_image_empty(const Image* img)
{
  gfx::Rect bounds;
  return !doc::algorithm::shrink_bounds(img, bounds, img->maskColor());
}

void collect_all_image_layers(LayerFolder* folder, std::vector<const LayerImage*>& out)
{
  for (Layer* layer : folder->getLayersList()) {
    if (layer->isFolder())
      collect_all_image_layers(static_cast<LayerFolder*>(layer), out);
    else if (layer->isImage())
      out.push_back(static_cast<const LayerImage*>(layer));
  }
}

int next_power_of_two(int v)
{
  int p = 1;
  while (p < v && p < 16384)
    p <<= 1;
  return p;
}

class ExportFileWindow : public app::gen::ExportFile {
public:
  ExportFileWindow(const Document* doc, const Site& site)
    : m_doc(doc)
    , m_sprite(doc->sprite())
    , m_site(site)
    , m_syncingFormat(false)
  {
    DocumentPreferences& docPref = Preferences::instance().document(doc);

    // Default output filename
    std::string defaultPath = docPref.saveCopy.filename();
    if (defaultPath.empty()) {
      defaultPath = replace_extension(doc->filename(), "png");
    }
    filename()->setText(defaultPath);

    // Format combobox
    for (const char* ext : kQuickFormats) {
      format()->addItem(base::string_to_upper(ext));
    }
    syncFormatFromFilename();

    // Resize combobox
    const char* scales[] = {
      "100%", "200%", "300%", "400%", "500%", "600%", "800%", "1000%", "1600%"
    };
    for (const char* s : scales)
      resize()->addItem(s);

    double savedScale = docPref.saveCopy.resizeScale();
    if (savedScale <= 0.0)
      savedScale = 1.0;
    char scaleBuf[32];
    std::snprintf(scaleBuf, sizeof(scaleBuf), "%g%%", savedScale * 100.0);
    resize()->getEntryWidget()->setText(scaleBuf);

    // Area combobox
    area()->addItem("Canvas");
    area()->addItem("Trim transparent");
    if (doc->isMaskVisible())
      area()->addItem("Selection");
    area()->setSelectedItemIndex(0);

    // Layers combobox
    layers()->addItem("Visible layers");
    layers()->addItem("All layers");
    if (site.layer())
      layers()->addItem("Current layer (" + site.layer()->name() + ")");
    std::vector<const LayerImage*> allLayers;
    collect_all_image_layers(m_sprite->folder(), allLayers);
    for (const LayerImage* layer : allLayers)
      layers()->addItem(new LayerListItem(layer));
    layers()->setSelectedItemIndex(0);

    // Frames combobox
    frames()->addItem("All frames");
    frames()->addItem("Current frame");
    if (hasSelectedFrames())
      frames()->addItem("Selected frames");
    for (const FrameTag* tag : m_sprite->frameTags())
      frames()->addItem(new TagListItem(tag));
    frames()->setSelectedItemIndex(0);

    // Animation direction combobox
    anidir()->addItem("Forward");
    anidir()->addItem("Reverse");
    anidir()->addItem("Ping-pong");
    anidir()->setSelectedItemIndex(0);

    // Wire signals
    browseButton()->Click.connect(base::Bind<void>(&ExportFileWindow::onBrowse, this));
    format()->Change.connect(base::Bind<void>(&ExportFileWindow::onFormatChange, this));
    filename()->Change.connect(base::Bind<void>(&ExportFileWindow::onFilenameChange, this));
    resize()->Change.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    resize()->getEntryWidget()->Change.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    padding()->Change.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    area()->Change.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    frames()->Change.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    anidir()->Change.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    powerOfTwo()->Click.connect(base::Bind<void>(&ExportFileWindow::updateOutputInfo, this));
    exportButton()->Click.connect(base::Bind<void>(&ExportFileWindow::onExportClick, this));

    updateOutputInfo();
  }

  std::string outputFilename() const { return filename()->text(); }

  double resizeScale() const {
    std::string text = resize()->getEntryWidget()->text();
    double val = std::strtod(text.c_str(), nullptr);
    if (val <= 0.0)
      return 1.0;
    return val / 100.0;
  }

  int paddingValue() const {
    int p = padding()->textInt();
    return p < 0 ? 0 : p;
  }

  ExportArea areaValue() const {
    int idx = area()->getSelectedItemIndex();
    if (idx == 1) return ExportArea::TrimTransparent;
    if (idx == 2) return ExportArea::Selection;
    return ExportArea::Canvas;
  }

  ExportAniDir aniDirValue() const {
    int idx = anidir()->getSelectedItemIndex();
    if (idx == 1) return ExportAniDir::Reverse;
    if (idx == 2) return ExportAniDir::PingPong;
    return ExportAniDir::Forward;
  }

  bool ignoreEmptyValue() const { return ignoreEmpty()->isSelected(); }
  bool powerOfTwoValue() const { return powerOfTwo()->isSelected(); }

  // 0 = Visible layers, 1 = All layers, 2 = Current layer (if site.layer()), else LayerListItem
  int layerMode() const { return layers()->getSelectedItemIndex(); }
  const Layer* selectedSpecificLayer() const {
    if (auto* item = dynamic_cast<const LayerListItem*>(layers()->getSelectedItem()))
      return item->layer();
    return nullptr;
  }

  std::vector<frame_t> selectedFrameSequence() const {
    std::vector<frame_t> baseFrames;
    if (auto* tagItem = dynamic_cast<const TagListItem*>(frames()->getSelectedItem())) {
      const FrameTag* tag = tagItem->tag();
      for (frame_t f = tag->fromFrame(); f <= tag->toFrame(); ++f)
        baseFrames.push_back(f);
    }
    else {
      int idx = frames()->getSelectedItemIndex();
      if (idx == 1) {
        baseFrames.push_back(m_site.frame());
      }
      else if (idx == 2 && hasSelectedFrames()) {
        auto range = App::instance()->timeline()->range();
        for (frame_t f = range.frameBegin(); f <= range.frameEnd(); ++f)
          baseFrames.push_back(f);
      }
      else {
        for (frame_t f = 0; f < m_sprite->totalFrames(); ++f)
          baseFrames.push_back(f);
      }
    }

    if (baseFrames.empty())
      baseFrames.push_back(0);

    switch (aniDirValue()) {
      case ExportAniDir::Forward:
        break;
      case ExportAniDir::Reverse:
        std::reverse(baseFrames.begin(), baseFrames.end());
        break;
      case ExportAniDir::PingPong:
        if (baseFrames.size() > 2) {
          for (int i = static_cast<int>(baseFrames.size()) - 2; i >= 1; --i)
            baseFrames.push_back(baseFrames[i]);
        }
        break;
    }

    return baseFrames;
  }

private:
  bool hasSelectedFrames() const {
    return App::instance()->timeline() &&
           App::instance()->timeline()->range().enabled();
  }

  void syncFormatFromFilename() {
    m_syncingFormat = true;
    std::string ext = base::string_to_lower(base::get_file_extension(filename()->text()));
    if (ext == "jpeg") ext = "jpg";
    if (ext == "aseprite") ext = "ase";
    int idx = 0;
    for (size_t i = 0; i < sizeof(kQuickFormats) / sizeof(kQuickFormats[0]); ++i) {
      if (ext == kQuickFormats[i]) {
        idx = static_cast<int>(i);
        break;
      }
    }
    format()->setSelectedItemIndex(idx);
    m_syncingFormat = false;
  }

  void onFormatChange() {
    if (m_syncingFormat)
      return;
    int idx = format()->getSelectedItemIndex();
    if (idx < 0 || idx >= static_cast<int>(sizeof(kQuickFormats) / sizeof(kQuickFormats[0])))
      return;
    m_syncingFormat = true;
    filename()->setText(replace_extension(filename()->text(), kQuickFormats[idx]));
    m_syncingFormat = false;
  }

  void onFilenameChange() {
    if (m_syncingFormat)
      return;
    syncFormatFromFilename();
  }

  void onBrowse() {
    std::string exts = get_writable_extensions();
    std::string picked = app::show_file_selector(
      "Export File", filename()->text(), exts, FileSelectorType::Save);
    if (!picked.empty()) {
      filename()->setText(picked);
      syncFormatFromFilename();
    }
  }

  void updateOutputInfo() {
    gfx::Rect baseRect = m_sprite->bounds();
    if (areaValue() == ExportArea::Selection && m_doc->isMaskVisible()) {
      gfx::Rect sel = m_doc->mask()->bounds().createIntersection(m_sprite->bounds());
      if (!sel.isEmpty())
        baseRect = sel;
    }

    double scale = resizeScale();
    int pad = paddingValue();

    int outW = std::max(1, static_cast<int>(std::lround(baseRect.w * scale))) + pad * 2;
    int outH = std::max(1, static_cast<int>(std::lround(baseRect.h * scale))) + pad * 2;
    if (powerOfTwoValue()) {
      outW = next_power_of_two(outW);
      outH = next_power_of_two(outH);
    }
    size_t nFrames = selectedFrameSequence().size();

    char buf[128];
    if (areaValue() == ExportArea::TrimTransparent) {
      std::snprintf(
        buf, sizeof(buf),
        "Output: Auto-trimmed (max %d x %d px)  |  %zu %s",
        outW, outH, nFrames, nFrames == 1 ? "frame" : "frames");
    }
    else {
      std::snprintf(
        buf, sizeof(buf),
        "Output: %d x %d px  |  %zu %s",
        outW, outH, nFrames, nFrames == 1 ? "frame" : "frames");
    }
    outputInfo()->setText(buf);
  }

  void onExportClick() {
    std::string outPath = outputFilename();
    if (outPath.empty()) {
      Alert::show("Export File<<Please choose an output filename.||&OK");
      return;
    }
    if (base::is_file(outPath)) {
      std::stringstream text;
      text << "Export File Warning<<Do you want to overwrite the existing file?<<"
           << base::get_file_name(outPath)
           << "||&Yes||&No";
      if (Alert::show(text.str().c_str()) != 1)
        return;
    }
    closeWindow(exportButton());
  }

  const Document* m_doc;
  const Sprite* m_sprite;
  Site m_site;
  bool m_syncingFormat;
};

} // anonymous namespace

class ExportFileCommand : public Command {
public:
  ExportFileCommand();
  Command* clone() const override { return new ExportFileCommand(*this); }

protected:
  bool onEnabled(Context* context) override;
  void onExecute(Context* context) override;
};

ExportFileCommand::ExportFileCommand()
  : Command("ExportFile", "Export File", CmdUIOnlyFlag)
{
}

bool ExportFileCommand::onEnabled(Context* context)
{
  return context->checkFlags(ContextFlags::ActiveDocumentIsWritable);
}

void ExportFileCommand::onExecute(Context* context)
{
  const ContextReader reader(context);
  const Document* srcDoc = reader.document();
  const Sprite* srcSprite = reader.sprite();
  if (!srcDoc || !srcSprite)
    return;

  Site site = context->activeSite();
  ExportFileWindow window(srcDoc, site);
  window.openWindowInForeground();
  if (window.closer() != window.exportButton())
    return;

  const std::string outFilename = window.outputFilename();
  const double scale = window.resizeScale();
  const int pad = window.paddingValue();
  const ExportArea exportArea = window.areaValue();
  const bool ignoreEmpty = window.ignoreEmptyValue();
  const bool padPot = window.powerOfTwoValue();
  const int layerMode = window.layerMode();
  const Layer* specificLayer = window.selectedSpecificLayer();
  const std::vector<frame_t> frameSeq = window.selectedFrameSequence();

  // Render each requested frame into an image.
  struct RenderedFrame {
    ImageRef image;
    int duration;
    frame_t srcFrame;
  };

  std::vector<RenderedFrame> rendered;
  rendered.reserve(frameSeq.size());

  std::vector<const LayerImage*> allLayers;
  if (layerMode == 1)
    collect_all_image_layers(srcSprite->folder(), allLayers);

  render::Render renderer;
  for (frame_t f : frameSeq) {
    ImageRef frameImg(Image::create(srcSprite->pixelFormat(),
                                    srcSprite->width(),
                                    srcSprite->height()));
    frameImg->setMaskColor(srcSprite->transparentColor());
    clear_image(frameImg.get(), srcSprite->transparentColor());

    if (specificLayer) {
      renderer.renderLayer(frameImg.get(), specificLayer, f);
    }
    else if (layerMode == 0) {
      renderer.renderSprite(frameImg.get(), srcSprite, f);
    }
    else if (layerMode == 1) {
      for (const LayerImage* l : allLayers)
        renderer.renderLayer(frameImg.get(), l, f);
    }
    else if (layerMode == 2 && site.layer()) {
      renderer.renderLayer(frameImg.get(), site.layer(), f);
    }
    else {
      renderer.renderSprite(frameImg.get(), srcSprite, f);
    }

    if (ignoreEmpty && is_image_empty(frameImg.get()))
      continue;

    rendered.push_back({ frameImg, srcSprite->frameDuration(f), f });
  }

  // Keep at least one blank frame if all frames were ignored.
  if (rendered.empty()) {
    ImageRef blank(Image::create(srcSprite->pixelFormat(),
                                 srcSprite->width(),
                                 srcSprite->height()));
    blank->setMaskColor(srcSprite->transparentColor());
    clear_image(blank.get(), srcSprite->transparentColor());
    rendered.push_back({ blank, srcSprite->frameDuration(frameSeq.front()), frameSeq.front() });
  }

  // Determine crop bounds.
  gfx::Rect cropBounds = srcSprite->bounds();
  if (exportArea == ExportArea::Selection && srcDoc->isMaskVisible()) {
    gfx::Rect sel = srcDoc->mask()->bounds().createIntersection(srcSprite->bounds());
    if (!sel.isEmpty())
      cropBounds = sel;
  }
  else if (exportArea == ExportArea::TrimTransparent) {
    gfx::Rect tight;
    for (const auto& rf : rendered) {
      gfx::Rect b;
      if (doc::algorithm::shrink_bounds(rf.image.get(), b, rf.image->maskColor()))
        tight = tight.isEmpty() ? b : tight.createUnion(b);
    }
    if (!tight.isEmpty())
      cropBounds = tight;
  }

  const int scaledW = std::max(1, static_cast<int>(std::lround(cropBounds.w * scale)));
  const int scaledH = std::max(1, static_cast<int>(std::lround(cropBounds.h * scale)));
  int finalW = scaledW + pad * 2;
  int finalH = scaledH + pad * 2;
  if (padPot) {
    finalW = next_power_of_two(finalW);
    finalH = next_power_of_two(finalH);
  }
  const int offsetX = (finalW - scaledW) / 2;
  const int offsetY = (finalH - scaledH) / 2;

  // Build a temporary sprite and document for non-destructive export.
  std::unique_ptr<Sprite> exportSprite(
    new Sprite(srcSprite->pixelFormat(), finalW, finalH,
               srcSprite->palette(0)->size()));
  exportSprite->setTransparentColor(srcSprite->transparentColor());
  exportSprite->setTotalFrames(frame_t(rendered.size()));

  LayerImage* exportLayer = new LayerImage(exportSprite.get());
  exportLayer->setName("Export");
  exportSprite->folder()->addLayer(exportLayer);

  for (size_t i = 0; i < rendered.size(); ++i) {
    frame_t dstFrame = frame_t(i);
    const Palette* pal = srcSprite->palette(rendered[i].srcFrame);
    if (i == 0 || *pal != *exportSprite->palette(dstFrame - 1)) {
      auto copyPal = pal->clone();
      copyPal->setFrame(dstFrame);
      exportSprite->setPalette(*copyPal, true);
    }

    exportSprite->setFrameDuration(dstFrame, rendered[i].duration);

    // Crop source frame to cropBounds.
    ImageRef cropped(crop_image(rendered[i].image.get(),
                                cropBounds.x, cropBounds.y,
                                cropBounds.w, cropBounds.h,
                                srcSprite->transparentColor()));

    // Scale with nearest-neighbor.
    ImageRef scaled = cropped;
    if (scaledW != cropBounds.w || scaledH != cropBounds.h) {
      scaled.reset(Image::create(srcSprite->pixelFormat(), scaledW, scaledH));
      scaled->setMaskColor(srcSprite->transparentColor());
      clear_image(scaled.get(), srcSprite->transparentColor());
      doc::algorithm::resize_image(
        cropped.get(), scaled.get(),
        doc::algorithm::RESIZE_METHOD_NEAREST_NEIGHBOR,
        pal, srcSprite->rgbMap(rendered[i].srcFrame),
        srcSprite->transparentColor());
    }

    // Apply optional padding / power-of-2 centering.
    ImageRef finalImg = scaled;
    if (finalW != scaledW || finalH != scaledH) {
      finalImg.reset(Image::create(srcSprite->pixelFormat(), finalW, finalH));
      finalImg->setMaskColor(srcSprite->transparentColor());
      clear_image(finalImg.get(), srcSprite->transparentColor());
      copy_image(finalImg.get(), scaled.get(), offsetX, offsetY);
    }

    std::shared_ptr<Cel> cel(new Cel(dstFrame, finalImg));
    exportLayer->addCel(cel);
  }

  std::unique_ptr<Document> exportDoc(new Document(exportSprite.release()));
  exportDoc->setFilename(outFilename);

  std::unique_ptr<FileOp> fop(
    FileOp::createSaveDocumentOperation(
      context, exportDoc.get(), outFilename.c_str(), ""));
  if (!fop)
    return;

  ExportFileJob job(fop.get());
  job.showProgressWindow();

  if (fop->hasError()) {
    Console console;
    console.printf(fop->error().c_str());
    return;
  }

  if (!fop->isStop()) {
    DocumentPreferences& docPref = Preferences::instance().document(srcDoc);
    docPref.saveCopy.filename(outFilename);
    docPref.saveCopy.resizeScale(scale);

    if (context->isUIAvailable()) {
      StatusBar::instance()->setStatusText(
        2000, "Exported %s (%dx%d).",
        base::get_file_name(outFilename).c_str(), finalW, finalH);
    }
  }
}

Command* CommandFactory::createExportFileCommand()
{
  return new ExportFileCommand;
}

} // namespace app
