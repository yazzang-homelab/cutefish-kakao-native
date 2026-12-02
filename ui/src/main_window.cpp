#include "main_window.h"

#include <algorithm>
#include <cctype>

#include "ui/geometry.h"
#include "ui/header_button.h"
#include "ui/layout.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window_header.h"

namespace ui = cutefish::ui;

namespace cutefish_kakao {

namespace {

std::string toLowerAscii(std::string s)
{
    for (char& c : s) {
        if (static_cast<unsigned char>(c) < 0x80) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return s;
}

bool containsCaseInsensitive(const std::string& haystack, const std::string& needle)
{
    if (needle.empty()) return true;
    return toLowerAscii(haystack).find(toLowerAscii(needle)) != std::string::npos;
}

std::string firstUtf8Char(const std::string& s)
{
    if (s.empty()) return "?";
    unsigned char c = static_cast<unsigned char>(s[0]);
    size_t len = 1;
    if ((c & 0xE0) == 0xC0) len = 2;
    else if ((c & 0xF0) == 0xE0) len = 3;
    else if ((c & 0xF8) == 0xF0) len = 4;
    if (len > s.size()) len = s.size();
    return s.substr(0, len);
}

ui::Color avatarColorForId(int64_t id)
{
    static const uint32_t kPalette[] = {
        0x5B8DEF, 0x35BF56, 0x8266FF, 0xCA64AC, 0xFEA042, 0x26A69A, 0x5C6BC0, 0xEC407A,
    };
    size_t idx = static_cast<size_t>((id < 0 ? -id : id) % 8);
    return ui::Color::rgb(kPalette[idx]);
}

class StatusDotView : public ui::View
{
public:
    void setColor(ui::Color c)
    {
        m_color = c;
        requestPaint();
    }

    ui::SizeF sizeHint() const override { return {10, 10}; }

protected:
    void paint(ui::Painter& painter) override
    {
        painter.fillEllipse(localRect(), m_color);
    }

private:
    ui::Color m_color = ui::accent::grey;
};

class AvatarCircleView : public ui::View
{
public:
    AvatarCircleView()
    {
        m_initial = addChild<ui::Label>("?");
        m_initial->setFontSize(16);
        m_initial->setWeight(700);
        m_initial->setTextAlignment(ui::Label::TextAlignment::Center);
        m_initial->setVerticallyCentered(true);
        m_initial->setColor(ui::Color::rgb(0xFFFFFF));
    }

    void configure(int64_t seedId, const std::string& name)
    {
        m_bg = avatarColorForId(seedId);
        m_initial->setText(firstUtf8Char(name));
        requestPaint();
    }

    ui::SizeF sizeHint() const override { return {44, 44}; }

protected:
    void layout() override { m_initial->setGeometry(localRect()); }

    void paint(ui::Painter& painter) override
    {
        painter.fillRoundedRect(localRect(), 17, m_bg, ui::Corners::Continuous);
    }

private:
    ui::Label* m_initial = nullptr;
    ui::Color m_bg = ui::accent::blue;
};

class UnreadBadgeView : public ui::View
{
public:
    UnreadBadgeView()
    {
        m_label = addChild<ui::Label>("");
        m_label->setFontSize(11);
        m_label->setWeight(700);
        m_label->setTextAlignment(ui::Label::TextAlignment::Center);
        m_label->setVerticallyCentered(true);
        m_label->setColor(ui::Color::rgb(0xFFFFFF));
        setVisible(false);
    }

    void setCount(int64_t count)
    {
        m_count = count;
        setVisible(count > 0);
        if (count > 0) {
            m_label->setText(count > 999 ? "999+" : std::to_string(count));
            requestLayout();
            requestPaint();
        }
    }

    ui::SizeF sizeHint() const override
    {
        if (m_count <= 0) return {0, 0};
        double w = std::max(20.0, m_label->sizeHint().width + 12.0);
        return {w, 20};
    }

protected:
    void layout() override { m_label->setGeometry(localRect()); }

    void paint(ui::Painter& painter) override
    {
        if (m_count <= 0) return;
        painter.fillRoundedRect(localRect(), 10, ui::accent::red);
    }

private:
    int64_t m_count = 0;
    ui::Label* m_label = nullptr;
};

class ListRowView : public ui::View
{
public:
    ListRowView()
    {
        setTracksHover(true);

        m_avatar = addChild<AvatarCircleView>();
        m_title = addChild<ui::Label>("");
        m_title->setFontSize(14);
        m_title->setWeight(600);
        m_title->setElide(ui::Label::Elide::Right);

        m_meta = addChild<ui::Label>("");
        m_meta->setFontSize(12);
        m_meta->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));

        m_time = addChild<ui::Label>("");
        m_time->setFontSize(11);
        m_time->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));
        m_time->setTextAlignment(ui::Label::TextAlignment::Right);

        m_subtitle = addChild<ui::Label>("");
        m_subtitle->setFontSize(12);
        m_subtitle->setElide(ui::Label::Elide::Right);
        m_subtitle->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().disabledText;
        }));

        m_badge = addChild<UnreadBadgeView>();
    }

    void bindRoom(const RoomSummary& room, std::function<void()> onDoubleClick)
    {
        m_onDoubleClick = std::move(onDoubleClick);
        m_avatar->configure(room.chatId, room.title.empty() ? "?" : room.title);
        m_title->setText(room.title.empty() ? "대화상대 없음" : room.title);
        m_meta->setText(room.memberCount > 2 ? std::to_string(room.memberCount) : "");
        m_subtitle->setText(room.lastMessage.empty() ? "대화 내용 없음" : room.lastMessage);
        m_time->setText(formatListTime(room.lastSendAt));
        m_badge->setCount(room.unreadCount);
        requestLayout();
        requestPaint();
    }

    void bindFriend(const FriendInfo& f, std::function<void()> onDoubleClick)
    {
        m_onDoubleClick = std::move(onDoubleClick);
        m_avatar->configure(f.userId, f.nickname);
        m_title->setText(f.nickname);
        m_meta->setText(f.favorite ? "★" : "");
        m_subtitle->setText(f.statusMessage);
        m_time->setText("");
        m_badge->setCount(0);
        requestLayout();
        requestPaint();
    }

    bool acceptsPointer() const override { return true; }

protected:
    void hoverChanged() override { requestPaint(); }

    void pointerPress(const ui::PointerEvent& event) override
    {
        if (event.button == ui::MouseButton::Left && event.clickCount >= 2 && m_onDoubleClick) {
            m_onDoubleClick();
        }
    }

    void layout() override
    {
        auto r = localRect();
        double padX = 14;
        double avatarSize = 44;
        m_avatar->setGeometry({padX, (r.height - avatarSize) * 0.5, avatarSize, avatarSize});

        double textLeft = padX + avatarSize + 12;
        double rightEdge = r.width - 14;

        double timeW = m_time->text().empty() ? 0 : m_time->sizeHint().width;
        if (timeW > 0) {
            m_time->setGeometry({rightEdge - timeW, 13, timeW, 16});
        } else {
            m_time->setGeometry({rightEdge, 13, 0, 0});
        }

        double metaW = m_meta->text().empty() ? 0 : m_meta->sizeHint().width + 4;
        double titleMaxW = std::max(40.0, rightEdge - timeW - (timeW > 0 ? 8.0 : 0.0) - metaW - textLeft);
        double titleNaturalW = m_title->sizeHint().width;
        double titleW = std::min(titleNaturalW, titleMaxW);
        m_title->setGeometry({textLeft, 12, titleW, 20});
        if (metaW > 0) {
            m_meta->setGeometry({textLeft + titleW + 4, 13, metaW, 18});
        } else {
            m_meta->setGeometry({textLeft, 13, 0, 0});
        }

        auto badgeSz = m_badge->sizeHint();
        double badgeSpace = badgeSz.width > 0 ? (badgeSz.width + 8.0) : 0.0;
        if (badgeSz.width > 0) {
            m_badge->setGeometry({rightEdge - badgeSz.width, 35, badgeSz.width, badgeSz.height});
        }
        double subW = std::max(20.0, rightEdge - badgeSpace - textLeft);
        m_subtitle->setGeometry({textLeft, 36, subW, 18});
    }

    void paint(ui::Painter& painter) override
    {
        if (isHovered()) {
            const auto& theme = ui::Theme::current();
            ui::Color hoverFill = theme.darkMode
                ? ui::Color::rgb(0xFFFFFF).withAlpha(0.06)
                : ui::Color::rgb(0x000000).withAlpha(0.045);
            painter.fillRoundedRect(localRect().adjusted(6, 1, -6, -1), 10, hoverFill);
        }
    }

private:
    AvatarCircleView* m_avatar = nullptr;
    ui::Label* m_title = nullptr;
    ui::Label* m_meta = nullptr;
    ui::Label* m_time = nullptr;
    ui::Label* m_subtitle = nullptr;
    UnreadBadgeView* m_badge = nullptr;
    std::function<void()> m_onDoubleClick;
};

} // namespace

MainWindow::MainWindow()
{
    m_window = std::make_unique<ui::Window>();
    m_window->setTitle("Cutefish KakaoTalk");
    m_window->resize({380, 680});
    m_window->setMinimumSize({320, 480});
    m_window->setRestoreId("main");
    m_window->onCloseRequested = [this]() {
        if (onCloseRequested) onCloseRequested();
    };

    m_headerMenu = std::make_unique<ui::Menu>();
    m_headerMenu->addItem("새로고침", [this]() {
        if (onRefresh) onRefresh();
    });
    m_headerMenu->addSeparator();
    m_headerMenu->addItem("로그아웃", [this]() {
        if (onLogout) onLogout();
    });
    m_headerMenu->addItem("종료", [this]() {
        if (onQuit) onQuit();
    });

    auto root = std::make_unique<ui::Column>();
    root->setSpacing(0);

    // Header
    auto* header = root->addChild<ui::WindowHeader>(42);
    {
        ui::LayoutHints hh;
        hh.fillWidth = true;
        hh.preferredHeight = 42;
        header->setLayoutHints(hh);
    }
    auto* headerRow = header->setContent<ui::Row>();
    headerRow->setSpacing(8);
    headerRow->setMargins({4, 0, 6, 0});

    m_connDot = headerRow->addChild<StatusDotView>();
    {
        ui::LayoutHints dh;
        dh.alignment = ui::Alignment::Center;
        dh.preferredWidth = 10;
        dh.preferredHeight = 10;
        m_connDot->setLayoutHints(dh);
    }

    m_titleLabel = headerRow->addChild<ui::Label>("카카오톡");
    m_titleLabel->setFontSize(14);
    m_titleLabel->setWeight(700);
    m_titleLabel->setVerticallyCentered(true);
    {
        ui::LayoutHints th;
        th.alignment = ui::Alignment::Center;
        th.stretch = 1;
        th.fillWidth = true;
        m_titleLabel->setLayoutHints(th);
    }

    auto* menuBtn = headerRow->addChild<ui::HeaderButton>("menu", 30);
    menuBtn->onClicked = [this, menuBtn]() {
        m_headerMenu->popupFor(menuBtn, 4);
    };
    {
        ui::LayoutHints mh;
        mh.alignment = ui::Alignment::Center;
        mh.preferredWidth = 30;
        mh.preferredHeight = 30;
        menuBtn->setLayoutHints(mh);
    }

    // Tabs: 친구 | 채팅
    auto* tabsContainer = root->addChild<ui::Column>();
    tabsContainer->setMargins({12, 6, 12, 6});
    tabsContainer->setSpacing(8);
    {
        ui::LayoutHints tch;
        tch.fillWidth = true;
        tabsContainer->setLayoutHints(tch);
    }

    m_tabs = tabsContainer->addChild<ui::SegmentedControl>(
        std::vector<std::string>{"친구", "채팅"},
        ui::SegmentedControl::Style::Segmented);
    m_tabs->setCurrentIndex(1, false);
    m_tabs->onCurrentChanged = [this](int idx) {
        // Only updates MainWindow's active tab view — open ChatRoomWindows stay independent!
        m_activeTab = idx;
        rebuildFilteredList();
    };
    {
        ui::LayoutHints sh;
        sh.fillWidth = true;
        m_tabs->setLayoutHints(sh);
    }

    m_searchField = tabsContainer->addChild<ui::SearchField>("이름 또는 채팅방 검색");
    m_searchField->onTextChanged = [this]() {
        rebuildFilteredList();
    };
    {
        ui::LayoutHints sfh;
        sfh.fillWidth = true;
        sfh.preferredHeight = 34;
        m_searchField->setLayoutHints(sfh);
    }

    // Virtualized ListView
    m_listView = root->addChild<ui::ListView>();
    m_listView->setRowHeight(64);
    m_listView->setSpacing(2);
    m_listView->setMargins({0, 4, 0, 4});
    m_listView->createItem = []() { return std::make_unique<ListRowView>(); };
    m_listView->bindItem = [this](ui::View* item, size_t row) {
        auto* rowView = static_cast<ListRowView*>(item);
        if (m_activeTab == 0) {
            if (row >= m_filteredFriendIdx.size()) return;
            const auto& f = m_friends[m_filteredFriendIdx[row]];
            int64_t uid = f.userId;
            rowView->bindFriend(f, [this, uid]() {
                if (onOpenDm) onOpenDm(uid);
            });
        } else {
            if (row >= m_filteredRoomIdx.size()) return;
            const auto& r = m_rooms[m_filteredRoomIdx[row]];
            int64_t cid = r.chatId;
            rowView->bindRoom(r, [this, cid]() {
                if (onOpenRoom) onOpenRoom(cid);
            });
        }
    };
    {
        ui::LayoutHints lvh;
        lvh.fillWidth = true;
        lvh.fillHeight = true;
        lvh.stretch = 1;
        m_listView->setLayoutHints(lvh);
    }

    // Footer bar
    auto* footer = root->addChild<ui::Column>();
    footer->setMargins({14, 6, 14, 10});
    {
        ui::LayoutHints fh;
        fh.fillWidth = true;
        footer->setLayoutHints(fh);
    }
    m_footerLabel = footer->addChild<ui::Label>("준비 중...");
    m_footerLabel->setFontSize(11);
    m_footerLabel->setElide(ui::Label::Elide::Right);
    m_footerLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
        return ui::Theme::current().disabledText;
    }));
    {
        ui::LayoutHints flh;
        flh.fillWidth = true;
        m_footerLabel->setLayoutHints(flh);
    }

    m_window->setContentView(std::move(root));
}

MainWindow::~MainWindow() = default;

void MainWindow::show() { m_window->show(); }
void MainWindow::hide() { m_window->hide(); }
void MainWindow::activate()
{
    m_window->show();
    m_window->activate();
}
bool MainWindow::isHidden() const { return m_window->isHidden(); }

void MainWindow::setAccountInfo(const std::string& nickname, const std::string& email)
{
    m_nickname = nickname;
    m_email = email;
    std::string label = nickname.empty() ? "카카오톡" : nickname;
    m_titleLabel->setText(label);
    updateFooter();
}

void MainWindow::setConnectionState(const std::string& state, const std::string& detail)
{
    m_connState = state;
    m_connDetail = detail;
    auto* dot = static_cast<StatusDotView*>(m_connDot);
    if (state == "connected") dot->setColor(ui::accent::green);
    else if (state == "connecting" || state == "reconnecting") dot->setColor(ui::accent::orange);
    else dot->setColor(ui::accent::red);
    updateFooter();
}

void MainWindow::setFriends(std::vector<FriendInfo> friends)
{
    m_friends = std::move(friends);
    if (m_activeTab == 0) rebuildFilteredList();
}

void MainWindow::setRooms(std::vector<RoomSummary> rooms, int64_t totalUnread)
{
    m_rooms = std::move(rooms);
    m_totalUnread = totalUnread;
    if (m_activeTab == 1) rebuildFilteredList();
    updateFooter();
}

void MainWindow::upsertRoomPreview(const RoomSummary& room, int64_t totalUnread)
{
    m_totalUnread = totalUnread;
    bool found = false;
    for (auto& existing : m_rooms) {
        if (existing.chatId == room.chatId) {
            existing = room;
            found = true;
            break;
        }
    }
    if (!found) m_rooms.push_back(room);
    std::sort(m_rooms.begin(), m_rooms.end(), [](const RoomSummary& a, const RoomSummary& b) {
        if (a.lastSendAt != b.lastSendAt) return a.lastSendAt > b.lastSendAt;
        return a.chatId < b.chatId;
    });
    if (m_activeTab == 1) rebuildFilteredList();
    updateFooter();
}

void MainWindow::rebuildFilteredList()
{
    const std::string q = m_searchField->text();
    if (m_activeTab == 0) {
        m_filteredFriendIdx.clear();
        for (size_t i = 0; i < m_friends.size(); ++i) {
            if (containsCaseInsensitive(m_friends[i].nickname, q) ||
                containsCaseInsensitive(m_friends[i].statusMessage, q)) {
                m_filteredFriendIdx.push_back(i);
            }
        }
        m_listView->setRowCount(m_filteredFriendIdx.size());
    } else {
        m_filteredRoomIdx.clear();
        for (size_t i = 0; i < m_rooms.size(); ++i) {
            if (containsCaseInsensitive(m_rooms[i].title, q) ||
                containsCaseInsensitive(m_rooms[i].lastMessage, q)) {
                m_filteredRoomIdx.push_back(i);
            }
        }
        m_listView->setRowCount(m_filteredRoomIdx.size());
    }
    m_listView->reload();
}

void MainWindow::updateFooter()
{
    std::string text = m_connDetail.empty() ? m_connState : m_connDetail;
    if (m_totalUnread > 0) {
        text += " · 안읽음 " + std::to_string(m_totalUnread);
    }
    text += " · 더블클릭해 독립 채팅창 열기";
    m_footerLabel->setText(text);
}

} // namespace cutefish_kakao
