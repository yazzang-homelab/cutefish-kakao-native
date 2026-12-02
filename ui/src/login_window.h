#pragma once

#include <functional>
#include <memory>
#include <string>

#include "ui/application.h"
#include "ui/button.h"
#include "ui/label.h"
#include "ui/text_field.h"
#include "ui/window.h"

namespace cutefish_kakao {

class LoginWindow
{
public:
    explicit LoginWindow(cutefish::ui::Application& app);
    ~LoginWindow();

    void show();
    void hide();
    void activate();

    void setBusy(bool busy, const std::string& statusText = {});
    void setError(const std::string& error);
    void showPasscode(const std::string& passcode, int remainingSeconds);
    void showCredentialsForm();

    std::function<void(const std::string& email, const std::string& password, const std::string& deviceName)> onLogin;
    std::function<void()> onCancelPasscode;
    std::function<void()> onQuitRequested;

private:
    void submitLogin();
    void updateCountdownLabel();

    cutefish::ui::Application& m_app;
    std::unique_ptr<cutefish::ui::Window> m_window;
    cutefish::ui::Label* m_statusLabel = nullptr;
    cutefish::ui::View* m_formBox = nullptr;
    cutefish::ui::TextField* m_emailField = nullptr;
    cutefish::ui::TextField* m_passwordField = nullptr;
    cutefish::ui::TextField* m_deviceField = nullptr;
    cutefish::ui::Button* m_loginButton = nullptr;

    cutefish::ui::View* m_passcodeBox = nullptr;
    cutefish::ui::Label* m_passcodeDigits = nullptr;
    cutefish::ui::Label* m_passcodeTimer = nullptr;
    cutefish::ui::Button* m_cancelButton = nullptr;

    int m_timerId = 0;
    int m_remainingSeconds = 0;
};

} // namespace cutefish_kakao
