#include "image_viewer.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/types.h>
#include <unistd.h>

#include "media_cache.h"
#include "ui/animated_image.h"
#include "ui/button.h"
#include "ui/clipboard.h"
#include "ui/geometry.h"
#include "ui/image_view.h"
#include "ui/keys.h"
#include "ui/layout.h"
#include "ui/painter.h"
#include "ui/window_header.h"

namespace ui = cutefish::ui;
namespace fs = std::filesystem;

namespace cutefish_kakao {

namespace {

bool isAnimatedExt(const std::string& extOrPath)
{
    std::string lower = extOrPath;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    auto endsWith = [&](const std::string& s) {
        return lower == s || (lower.size() > s.size() + 1 && lower.compare(lower.size() - s.size() - 1, s.size() + 1, "." + s) == 0);
    };
    return endsWith("gif") || endsWith("webp");
}

std::string mimeForImageExt(const std::string& pathOrExt)
{
    std::string lower = pathOrExt;
    for (char& c : lower) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (lower.find("png") != std::string::npos) return "image/png";
    if (lower.find("gif") != std::string::npos) return "image/gif";
    if (lower.find("webp") != std::string::npos) return "image/webp";
    return "image/jpeg";
}

void openWithXdgOpen(const std::string& path)
{
    if (path.empty()) return;
    pid_t pid = ::fork();
    if (pid == 0) {
        ::execlp("xdg-open", "xdg-open", path.c_str(), nullptr);
        ::_exit(127);
    }
}

} // namespace

class ImageViewerWindow::StageView : public ui::View
{
public:
    explicit StageView(ui::Window* ownerWindow)
        : m_ownerWindow(ownerWindow)
    {
        m_statusLabel = addChild<ui::Label>("사진 불러오는 중...");
        m_statusLabel->setFontSize(14);
        m_statusLabel->setTextAlignment(ui::Label::TextAlignment::Center);
        m_statusLabel->setVerticallyCentered(true);
        m_statusLabel->setColor(ui::Color::rgb(0xC8CDD5));

        m_imageView = addChild<ui::ImageView>();
        m_imageView->setFillMode(ui::ImageView::FillMode::PreserveAspectFit);
        m_imageView->setAutoTransform(true);
        m_imageView->setVisible(false);
        m_imageView->onStatusChanged = [this](ui::ImageView::Status st) {
            if (st == ui::ImageView::Status::Ready) {
                m_statusLabel->setVisible(false);
                m_imageView->setVisible(true);
                requestLayout();
                requestPaint();
            } else if (st == ui::ImageView::Status::Error) {
                m_imageView->setVisible(false);
                m_statusLabel->setText("이미지를 표시할 수 없습니다.");
                m_statusLabel->setVisible(true);
                requestPaint();
            }
        };
    }

    ~StageView() override
    {
        m_anim.reset();
    }

    void showLoading()
    {
        m_anim.reset();
        m_animPath.clear();
        m_imageView->setSource("");
        m_imageView->setVisible(false);
        m_statusLabel->setText("사진 불러오는 중...");
        m_statusLabel->setVisible(true);
        requestLayout();
        requestPaint();
    }

    void showError(const std::string& text)
    {
        m_anim.reset();
        m_animPath.clear();
        m_imageView->setSource("");
        m_imageView->setVisible(false);
        m_statusLabel->setText(text);
        m_statusLabel->setVisible(true);
        requestLayout();
        requestPaint();
    }

    void showFile(const std::string& path, const std::string& ext)
    {
        if (path.empty()) {
            showError("이미지를 불러올 수 없습니다.");
            return;
        }
        if (isAnimatedExt(ext.empty() ? path : ext) && m_ownerWindow) {
            m_imageView->setVisible(false);
            m_imageView->setSource("");
            m_statusLabel->setText("이미지 여는 중...");
            m_statusLabel->setVisible(true);
            m_animPath = path;
            m_anim = std::make_unique<ui::AnimatedImage>(m_ownerWindow);
            m_anim->onLoaded = [this, path](bool ok) {
                if (m_animPath != path) return;
                if (ok) {
                    m_statusLabel->setVisible(false);
                    requestPaint();
                } else {
                    m_anim.reset();
                    m_imageView->setSource(path);
                }
            };
            m_anim->onFrameChanged = [this]() { requestPaint(); };
            m_anim->load(path);
            return;
        }

        m_anim.reset();
        m_animPath.clear();
        m_statusLabel->setVisible(false);
        m_imageView->setVisible(true);
        m_imageView->setSource(path);
        requestLayout();
        requestPaint();
    }

protected:
    void layout() override
    {
        auto r = localRect();
        m_statusLabel->setGeometry(r);
        m_imageView->setGeometry(r.adjusted(16, 16, -16, -16));
    }

    void paint(ui::Painter& painter) override
    {
        painter.fillRect(localRect(), ui::Color::rgb(0x14161A));
        if (m_anim && m_anim->isLoaded()) {
            auto sz = m_anim->size();
            auto avail = localRect().adjusted(16, 16, -16, -16);
            if (sz.width() > 0 && sz.height() > 0 && avail.width > 0 && avail.height > 0) {
                double scale = std::min(avail.width / sz.width(), avail.height / sz.height());
                scale = std::min(scale, 2.0);
                double dw = sz.width() * scale;
                double dh = sz.height() * scale;
                ui::RectF dst{
                    avail.x + (avail.width - dw) * 0.5,
                    avail.y + (avail.height - dh) * 0.5,
                    dw,
                    dh,
                };
                m_anim->draw(painter, dst, true);
            }
        }
    }

private:
    ui::Window* m_ownerWindow = nullptr;
    ui::Label* m_statusLabel = nullptr;
    ui::ImageView* m_imageView = nullptr;
    std::unique_ptr<ui::AnimatedImage> m_anim;
    std::string m_animPath;
};

ImageViewerWindow::ImageViewerWindow(MediaCache& cache,
                                     std::vector<Item> items,
                                     size_t initialIndex)
    : m_cache(cache)
    , m_items(std::move(items))
    , m_index(m_items.empty() ? 0 : std::min(initialIndex, m_items.size() - 1))
{
    m_window = std::make_unique<ui::Window>();
    m_window->setTitle("사진 보기");
    m_window->resize({820, 640});
    m_window->setMinimumSize({480, 380});
    m_window->setHeaderDarkMode(true);
    m_window->onCloseRequested = [this]() {
        if (onClosed) onClosed();
    };
    m_window->addShortcut(0, ui::key::Escape, [this]() {
        if (onClosed) onClosed();
    });
    m_window->addShortcut(0, ui::key::Left, [this]() { prevImage(); });
    m_window->addShortcut(0, ui::key::Right, [this]() { nextImage(); });

    m_toast = std::make_unique<ui::Toast>(m_window.get());

    auto root = std::make_unique<ui::Column>();
    root->setSpacing(0);

    auto* header = root->addChild<ui::WindowHeader>(42);
    {
        ui::LayoutHints hh;
        hh.fillWidth = true;
        hh.preferredHeight = 42;
        header->setLayoutHints(hh);
    }
    auto* headerRow = header->setContent<ui::Row>();
    headerRow->setSpacing(6);
    headerRow->setMargins({6, 0, 10, 0});

    m_indexLabel = headerRow->addChild<ui::Label>("사진 보기");
    m_indexLabel->setFontSize(13);
    m_indexLabel->setWeight(600);
    m_indexLabel->setColor(ui::Color::rgb(0xECEFF4));
    {
        ui::LayoutHints lh;
        lh.alignment = ui::Alignment::Center;
        lh.stretch = 1;
        lh.fillWidth = true;
        m_indexLabel->setLayoutHints(lh);
    }

    auto* prevBtn = headerRow->addChild<ui::Button>("◀");
    prevBtn->onClicked = [this]() { prevImage(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 34;
        bh.preferredHeight = 28;
        prevBtn->setLayoutHints(bh);
    }
    m_prevBtn = prevBtn;

    auto* nextBtn = headerRow->addChild<ui::Button>("▶");
    nextBtn->onClicked = [this]() { nextImage(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 34;
        bh.preferredHeight = 28;
        nextBtn->setLayoutHints(bh);
    }
    m_nextBtn = nextBtn;

    auto* copyBtn = headerRow->addChild<ui::Button>("복사");
    copyBtn->onClicked = [this]() { copyCurrentImage(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 54;
        bh.preferredHeight = 28;
        copyBtn->setLayoutHints(bh);
    }

    auto* saveBtn = headerRow->addChild<ui::Button>("저장");
    saveBtn->onClicked = [this]() { saveCurrentAs(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 54;
        bh.preferredHeight = 28;
        saveBtn->setLayoutHints(bh);
    }

    auto* openBtn = headerRow->addChild<ui::Button>("외부 앱");
    openBtn->onClicked = [this]() { openExternal(); };
    {
        ui::LayoutHints bh;
        bh.alignment = ui::Alignment::Center;
        bh.preferredWidth = 68;
        bh.preferredHeight = 28;
        openBtn->setLayoutHints(bh);
    }

    m_stage = root->addChild<StageView>(m_window.get());
    {
        ui::LayoutHints sh;
        sh.fillWidth = true;
        sh.fillHeight = true;
        sh.stretch = 1;
        m_stage->setLayoutHints(sh);
    }

    m_window->setContentView(std::move(root));
    loadIndex(m_index);
}

ImageViewerWindow::~ImageViewerWindow()
{
    *m_alive = false;
    m_fileChooser.reset();
    m_toast.reset();
    if (m_window) {
        m_window->setContentView(nullptr);
    }
    m_window.reset();
}

void ImageViewerWindow::show()
{
    m_window->show();
}

void ImageViewerWindow::activate()
{
    m_window->show();
    m_window->activate();
}

void ImageViewerWindow::updateControls()
{
    if (m_items.size() > 1) {
        m_indexLabel->setText(
            "사진 " + std::to_string(m_index + 1) + " / " + std::to_string(m_items.size()));
        m_prevBtn->setVisible(true);
        m_nextBtn->setVisible(true);
        m_prevBtn->setEnabled(m_index > 0);
        m_nextBtn->setEnabled(m_index + 1 < m_items.size());
    } else {
        m_indexLabel->setText("사진 보기");
        m_prevBtn->setVisible(false);
        m_nextBtn->setVisible(false);
    }
}

void ImageViewerWindow::loadIndex(size_t index)
{
    if (m_items.empty()) {
        m_stage->showError("표시할 이미지가 없습니다.");
        return;
    }
    m_index = std::min(index, m_items.size() - 1);
    updateControls();

    auto& item = m_items[m_index];
    std::error_code ec;
    if (!item.localPath.empty() && fs::is_regular_file(item.localPath, ec) && fs::file_size(item.localPath, ec) > 0) {
        m_stage->showFile(item.localPath, item.ext);
        return;
    }

    if (auto cached = m_cache.cachedPathIfExists(item.url)) {
        item.localPath = *cached;
        m_stage->showFile(item.localPath, item.ext);
        return;
    }

    if (item.url.empty()) {
        m_stage->showError("이미지 URL이 없습니다.");
        return;
    }

    m_stage->showLoading();
    std::weak_ptr<bool> weakAlive = m_alive;
    size_t targetIdx = m_index;
    std::string ext = item.ext;
    m_cache.fetchUrl(
        item.url,
        ext,
        item.chatId,
        item.logId,
        true,
        [this, weakAlive, targetIdx, ext](const std::string& path) {
            if (weakAlive.expired()) return;
            if (targetIdx < m_items.size() && !path.empty()) {
                m_items[targetIdx].localPath = path;
            }
            if (m_index != targetIdx) return;
            if (path.empty()) {
                m_stage->showError("이미지를 불러올 수 없습니다.");
            } else {
                m_stage->showFile(path, ext);
            }
        });
}

void ImageViewerWindow::prevImage()
{
    if (m_index > 0) {
        loadIndex(m_index - 1);
    }
}

void ImageViewerWindow::nextImage()
{
    if (m_index + 1 < m_items.size()) {
        loadIndex(m_index + 1);
    }
}

void ImageViewerWindow::saveCurrentAs()
{
    if (m_index >= m_items.size()) return;
    const auto& item = m_items[m_index];
    if (item.localPath.empty()) {
        m_toast->show("아직 이미지를 불러오는 중입니다.", ui::Toast::Short);
        return;
    }

    m_fileChooser = std::make_unique<ui::FileChooser>(m_window.get());
    m_fileChooser->setMode(ui::FileChooser::Mode::SaveFile);
    m_fileChooser->setTitle("사진 저장");
    std::string ext = item.ext.empty() ? "jpg" : item.ext;
    m_fileChooser->setCurrentFile("kakao_photo_" + std::to_string(m_index + 1) + "." + ext);
    std::string src = item.localPath;
    m_fileChooser->onAccepted = [this, src](const std::vector<std::string>& paths, const std::string&) {
        if (paths.empty() || paths[0].empty()) return;
        if (MediaCache::saveFileAs(src, paths[0])) {
            m_toast->show("사진을 저장했습니다.", ui::Toast::Short);
        } else {
            m_toast->show("사진 저장에 실패했습니다.", ui::Toast::Short);
        }
    };
    m_fileChooser->open();
}

void ImageViewerWindow::copyCurrentImage()
{
    if (m_index >= m_items.size()) return;
    const auto& item = m_items[m_index];
    if (item.localPath.empty()) {
        m_toast->show("아직 이미지를 불러오는 중입니다.", ui::Toast::Short);
        return;
    }
    std::ifstream in(item.localPath, std::ios::binary);
    if (!in) {
        m_toast->show("이미지 파일을 읽을 수 없습니다.", ui::Toast::Short);
        return;
    }
    std::ostringstream buf;
    buf << in.rdbuf();
    std::string bytes = buf.str();
    if (bytes.empty()) return;

    ui::MimeData mime;
    mime.setData(mimeForImageExt(item.ext.empty() ? item.localPath : item.ext), bytes);
    mime.setUrls({"file://" + item.localPath});
    ui::Clipboard::setMimeData(mime);
    m_toast->show("이미지를 클립보드에 복사했습니다.", ui::Toast::Short);
}

void ImageViewerWindow::openExternal()
{
    if (m_index >= m_items.size()) return;
    const auto& item = m_items[m_index];
    if (item.localPath.empty()) {
        m_toast->show("아직 이미지를 불러오는 중입니다.", ui::Toast::Short);
        return;
    }
    openWithXdgOpen(item.localPath);
}

} // namespace cutefish_kakao
