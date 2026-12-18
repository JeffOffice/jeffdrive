#pragma once
// The notice "files deleted from the drive earlier are still on this computer": one window for the whole computer, listing the files (the
// first few, then "and N more"), with the two choices. Neither choice is the default: Enter does nothing. Escape, or closing the window,
// is "decide later": the files stay where they are and the notice comes back from the Status card.

#include <QDialog>
#include <QPointer>
#include <QStringList>

class QLabel;
class QWidget;
class QPushButton;

namespace jd {

class ComebackModel;

class ComebackNotice : public QDialog {
    Q_OBJECT
public:
    explicit ComebackNotice(QWidget *parent = nullptr);
    // The files that wait (all of them; the list is cut for the screen here).
    void setPaths(const QStringList &paths);
    QStringList paths() const { return m_paths; }
    // An answer is under way: the choices are off, and the notice says so (a click then would be dropped).
    void setBusy(bool busy);

    static constexpr int kShown = 5;   // files named before "and N more"
    static QString title(int count);
    static QString text(int count);
    static QString listText(const QStringList &paths, const QLocale &locale);

Q_SIGNALS:
    void deleteHereChosen();
    void keepChosen();
    void decideLater();

public Q_SLOTS:
    void reject() override;

private:
    QStringList m_paths;
    QLabel *m_text, *m_files, *m_busy;
    QPushButton *m_delete, *m_keep;
};

// Shows the notice when the model asks for it, keeps its list right while it is open, closes it when nothing waits, and carries the choice
// to the model. One notice for the computer.
class ComebackNoticeHost : public QObject {
    Q_OBJECT
public:
    // `model` is not owned and must outlive the host. `parent`: the main window; the notice is shown over it while it is up, and as a window
    // of its own while it is hidden (to the tray), so it is never hidden with it.
    ComebackNoticeHost(ComebackModel *model, QWidget *parent = nullptr);
    ~ComebackNoticeHost() override;
    ComebackNotice *notice() { return m_notice.data(); }

private:
    ComebackModel *m_model;
    QPointer<ComebackNotice> m_notice;
    QPointer<QWidget> m_parent;
};

} // namespace jd
