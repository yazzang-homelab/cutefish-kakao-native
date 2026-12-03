#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "ui/file_chooser.h"
#include "ui/label.h"
#include "ui/toast.h"
#include "ui/window.h"

namespace cutefish_kakao {

class MediaCache;

class ImageViewerWindow
{
public:
    struct Item
    {
        std::string localPath;
        std::string url;
        std::string ext;
        int64_t chatId = 0;
        int64_t logId = 0;
    };

    ImageViewerWindow(MediaCache& cache,
                      std::vector<Item> items,
                      size_t initialIndex = 0);
    ~ImageViewerWindow();

    void show();
    void activate();

    std::function<void()> onClosed;

private:
    class StageView;

    void loadIndex(size_t index);
    void prevImage();
    void nextImage();
    void saveCurrentAs();
    void copyCurrentImage();
    void openExternal();
    void updateControls();

    MediaCache& m_cache;
    std::vector<Item> m_items;
    size_t m_index = 0;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

    std::unique_ptr<cutefish::ui::Window> m_window;
    std::unique_ptr<cutefish::ui::Toast> m_toast;
    std::unique_ptr<cutefish::ui::FileChooser> m_fileChooser;
    cutefish::ui::Label* m_indexLabel = nullptr;
    cutefish::ui::View* m_prevBtn = nullptr;
    cutefish::ui::View* m_nextBtn = nullptr;
    StageView* m_stage = nullptr;
};

} // namespace cutefish_kakao
