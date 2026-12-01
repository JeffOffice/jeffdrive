#pragma once
// The recovery key on the clipboard does not stay there: a minute after it was copied it is cleared, if the clipboard still holds
// exactly that text (something else the person copied since is left alone), and at once when the setup ends.

#include <QObject>
#include <QString>
#include <QTimer>

namespace jd {

class ClipboardGuard : public QObject {
    Q_OBJECT
public:
    static constexpr int kDefaultLifetimeMs = 60000;
    explicit ClipboardGuard(QObject *parent = nullptr);
    ~ClipboardGuard() override;
    void setLifetimeMs(int ms) { m_lifetimeMs = ms; }
    void copied(const QString &text);   // `text` was just put on the clipboard: watch for it
    bool clearIfHolds();                // clears the clipboard now when it holds exactly the watched text; true when it did
    bool watching() const { return m_timer.isActive(); }

private:
    QTimer m_timer;
    QString m_text;
    int m_lifetimeMs = kDefaultLifetimeMs;
};

} // namespace jd
