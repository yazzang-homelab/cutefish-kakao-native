#include "login_window.h"

#include "base/event_loop.h"
#include "ui/geometry.h"
#include "ui/keys.h"
#include "ui/layout.h"
#include "ui/painter.h"
#include "ui/theme.h"
#include "ui/window_header.h"

namespace ui = cutefish::ui;

namespace cutefish_kakao {

namespace {

class EmblemView : public ui::View
{
public:
    EmblemView()
    {
        auto* label = addChild<ui::Label>("TALK");
        label->setFontSize(16);
        label->setWeight(800);
        label->setTextAlignment(ui::Label::TextAlignment::Center);
        label->setVerticallyCentered(true);
        label->setColor(ui::Color::rgb(0x3C1E1E));
        m_label = label;
    }

    ui::SizeF sizeHint() const override { return {72, 72}; }

protected:
    void layout() override
    {
        m_label->setGeometry(localRect());
    }

    void paint(ui::Painter& painter) override
    {
        painter.fillRoundedRect(localRect(), 22, ui::Color::rgb(0xFEE500), ui::Corners::Continuous);
    }

private:
    ui::Label* m_label = nullptr;
};

class PasscodeCard : public ui::View
{
public:
    explicit PasscodeCard(ui::Label* digitsLabel)
        : m_digits(digitsLabel)
    {
        addChild(std::unique_ptr<ui::View>(digitsLabel));
    }

    ui::SizeF sizeHint() const override { return {220, 72}; }

protected:
    void layout() override
    {
        m_digits->setGeometry(localRect());
    }

    void paint(ui::Painter& painter) override
    {
        const auto& theme = ui::Theme::current();
        ui::Color bg = theme.darkMode ? ui::Color::rgb(0x2C2D32) : ui::Color::rgb(0xF6F7F9);
        ui::Color border = theme.darkMode ? ui::Color::rgb(0x3F4148) : ui::Color::rgb(0xDCDFE5);
        painter.fillRoundedRect(localRect(), 14, bg, ui::Corners::Continuous);
        painter.strokeRoundedRect(localRect(), 14, border, 1, ui::Corners::Continuous);
    }

private:
    ui::Label* m_digits;
};

} // namespace

LoginWindow::LoginWindow(ui::Application& app)
    : m_app(app)
{
    m_window = std::make_unique<ui::Window>();
    m_window->setTitle("Cutefish KakaoTalk — 로그인");
    m_window->resize({380, 520});
    m_window->setMinimumSize({360, 480});
    m_window->setRestoreId("login");
    m_window->onCloseRequested = [this]() {
        if (onQuitRequested) onQuitRequested();
    };

    auto root = std::make_unique<ui::Column>();
    root->setSpacing(0);

    auto* header = root->addChild<ui::WindowHeader>(40);
    header->setMaximizeVisible(false);
    header->setMaximizeEnabled(false);
    {
        ui::LayoutHints hh;
        hh.fillWidth = true;
        hh.preferredHeight = 40;
        header->setLayoutHints(hh);
    }

    auto* body = root->addChild<ui::Column>();
    body->setMargins({28, 12, 28, 24});
    body->setSpacing(10);
    {
        ui::LayoutHints bh;
        bh.fillWidth = true;
        bh.fillHeight = true;
        body->setLayoutHints(bh);
    }

    auto* emblem = body->addChild<EmblemView>();
    {
        ui::LayoutHints eh;
        eh.alignment = ui::Alignment::Center;
        eh.preferredWidth = 72;
        eh.preferredHeight = 72;
        emblem->setLayoutHints(eh);
    }

    auto* title = body->addChild<ui::Label>("Cutefish KakaoTalk");
    title->setFontSize(20);
    title->setWeight(700);
    title->setTextAlignment(ui::Label::TextAlignment::Center);
    {
        ui::LayoutHints th;
        th.fillWidth = true;
        body->setSpacing(6);
        title->setLayoutHints(th);
    }

    auto* subtitle = body->addChild<ui::Label>("Linux Native · Android Tablet 26.8.2");
    subtitle->setFontSize(12);
    subtitle->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
        return ui::Theme::current().disabledText;
    }));
    subtitle->setTextAlignment(ui::Label::TextAlignment::Center);
    {
        ui::LayoutHints sh;
        sh.fillWidth = true;
        subtitle->setLayoutHints(sh);
    }

    // Form container
    auto* formCol = body->addChild<ui::Column>();
    formCol->setSpacing(10);
    formCol->setMargins({0, 14, 0, 4});
    {
        ui::LayoutHints fh;
        fh.fillWidth = true;
        formCol->setLayoutHints(fh);
    }
    m_formBox = formCol;

    m_emailField = formCol->addChild<ui::TextField>();
    m_emailField->setPlaceholder("카카오계정 이메일");
    m_emailField->setInputPurpose(ui::TextPurpose::Email);
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 40;
        m_emailField->setLayoutHints(lh);
    }

    m_passwordField = formCol->addChild<ui::TextField>();
    m_passwordField->setPlaceholder("비밀번호");
    m_passwordField->setEchoMode(ui::TextField::EchoMode::Password);
    m_passwordField->onAccepted = [this]() { submitLogin(); };
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 40;
        m_passwordField->setLayoutHints(lh);
    }

    m_deviceField = formCol->addChild<ui::TextField>("SM-X700");
    m_deviceField->setPlaceholder("기기 모델명 (기본: SM-X700)");
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 36;
        m_deviceField->setLayoutHints(lh);
    }

    m_loginButton = formCol->addChild<ui::Button>("로그인");
    m_loginButton->onClicked = [this]() { submitLogin(); };
    {
        ui::LayoutHints lh;
        lh.fillWidth = true;
        lh.preferredHeight = 42;
        m_loginButton->setLayoutHints(lh);
    }

    // 2FA Passcode container (hidden initially)
    auto* passCol = body->addChild<ui::Column>();
    passCol->setSpacing(12);
    passCol->setMargins({0, 14, 0, 8});
    passCol->setVisible(false);
    {
        ui::LayoutHints ph;
        ph.fillWidth = true;
        passCol->setLayoutHints(ph);
    }
    m_passcodeBox = passCol;

    auto* guide = passCol->addChild<ui::Label>(
        "새 기기 등록이 필요합니다.\n모바일 카카오톡 → 설정 → 보안에서 아래 번호를 승인해 주세요.");
    guide->setWrap(true);
    guide->setFontSize(13);
    guide->setTextAlignment(ui::Label::TextAlignment::Center);
    {
        ui::LayoutHints gh;
        gh.fillWidth = true;
        guide->setLayoutHints(gh);
    }

    m_passcodeDigits = new ui::Label("----");
    m_passcodeDigits->setFontSize(32);
    m_passcodeDigits->setWeight(800);
    m_passcodeDigits->setLetterSpacing(6);
    m_passcodeDigits->setTextAlignment(ui::Label::TextAlignment::Center);
    m_passcodeDigits->setVerticallyCentered(true);
    auto* card = passCol->addChild<PasscodeCard>(m_passcodeDigits);
    {
        ui::LayoutHints ch;
        ch.alignment = ui::Alignment::Center;
        ch.preferredWidth = 220;
        ch.preferredHeight = 72;
        card->setLayoutHints(ch);
    }

    m_passcodeTimer = passCol->addChild<ui::Label>("남은 시간: 180초");
    m_passcodeTimer->setFontSize(12);
    m_passcodeTimer->setTextAlignment(ui::Label::TextAlignment::Center);
    {
        ui::LayoutHints th;
        th.fillWidth = true;
        m_passcodeTimer->setLayoutHints(th);
    }

    m_cancelButton = passCol->addChild<ui::Button>("인증 취소");
    m_cancelButton->onClicked = [this]() {
        if (m_timerId > 0) {
            m_app.loop().stopTimer(m_timerId);
            m_timerId = 0;
        }
        if (onCancelPasscode) onCancelPasscode();
    };
    {
        ui::LayoutHints ch;
        ch.fillWidth = true;
        ch.preferredHeight = 40;
        m_cancelButton->setLayoutHints(ch);
    }

    m_statusLabel = body->addChild<ui::Label>("");
    m_statusLabel->setWrap(true);
    m_statusLabel->setFontSize(12);
    m_statusLabel->setTextAlignment(ui::Label::TextAlignment::Center);
    {
        ui::LayoutHints sh;
        sh.fillWidth = true;
        m_statusLabel->setLayoutHints(sh);
    }

    body->addStretch(1);

    auto* tipLabel = body->addChild<ui::Label>(
        "공식 세션만 사용 (로컬 비밀번호 미저장) · 테스트용: --demo");
    tipLabel->setFontSize(11);
    tipLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
        return ui::Theme::current().disabledText;
    }));
    tipLabel->setTextAlignment(ui::Label::TextAlignment::Center);
    {
        ui::LayoutHints th;
        th.fillWidth = true;
        tipLabel->setLayoutHints(th);
    }

    m_window->setContentView(std::move(root));
}

LoginWindow::~LoginWindow()
{
    if (m_timerId > 0) {
        m_app.loop().stopTimer(m_timerId);
        m_timerId = 0;
    }
}

void LoginWindow::show()
{
    m_window->show();
    m_emailField->setFocus(ui::FocusReason::Other);
}

void LoginWindow::hide()
{
    if (m_timerId > 0) {
        m_app.loop().stopTimer(m_timerId);
        m_timerId = 0;
    }
    m_window->hide();
}

void LoginWindow::activate()
{
    m_window->show();
    m_window->activate();
}

void LoginWindow::submitLogin()
{
    if (!onLogin) return;
    onLogin(m_emailField->text(), m_passwordField->text(), m_deviceField->text());
}

void LoginWindow::setBusy(bool busy, const std::string& statusText)
{
    m_emailField->setEnabled(!busy);
    m_passwordField->setEnabled(!busy);
    m_deviceField->setEnabled(!busy);
    m_loginButton->setEnabled(!busy);
    if (!statusText.empty()) {
        m_statusLabel->setColor(ui::ColorRecipe([](const ui::ColorProvider&) {
            return ui::Theme::current().text;
        }));
        m_statusLabel->setText(statusText);
    }
}

void LoginWindow::setError(const std::string& error)
{
    setBusy(false, "");
    m_statusLabel->setColor(ui::ColorRecipe(ui::accent::red));
    m_statusLabel->setText(error);
}

void LoginWindow::showCredentialsForm()
{
    if (m_timerId > 0) {
        m_app.loop().stopTimer(m_timerId);
        m_timerId = 0;
    }
    m_passcodeBox->setVisible(false);
    m_formBox->setVisible(true);
    setBusy(false, "");
}

void LoginWindow::showPasscode(const std::string& passcode, int remainingSeconds)
{
    m_formBox->setVisible(false);
    m_passcodeBox->setVisible(true);
    m_statusLabel->setText("");
    m_passcodeDigits->setText(passcode);
    m_remainingSeconds = remainingSeconds;
    updateCountdownLabel();

    if (m_timerId > 0) {
        m_app.loop().stopTimer(m_timerId);
        m_timerId = 0;
    }
    m_timerId = m_app.loop().startTimer(std::chrono::seconds(1), true, [this]() {
        if (m_remainingSeconds > 0) {
            --m_remainingSeconds;
        }
        updateCountdownLabel();
        if (m_remainingSeconds <= 0 && m_timerId > 0) {
            m_app.loop().stopTimer(m_timerId);
            m_timerId = 0;
        }
    });
}

void LoginWindow::updateCountdownLabel()
{
    m_passcodeTimer->setText("승인 대기 중 · 남은 시간: " + std::to_string(m_remainingSeconds) + "초");
}

} // namespace cutefish_kakao
