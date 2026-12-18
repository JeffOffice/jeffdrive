#pragma once
// The notice "files deleted from the drive earlier are still on this computer": one window for the whole computer, listing the files (the
// first few, then "and N more"), with the two choices. Neither choice is the default: Enter does nothing. Escape, or closing the window,
// is "decide later": the files stay where they are and the notice comes back from the Status card.

#include <QDialog>
#include <QStringList>

class QLabel;
class QPushButton;

namespace jd {

class ComebackNotice : public QDialog {
    Q_OBJECT
public:
    explicit ComebackNotice(QWidget *parent = nullptr);
    // The files that wait (all of them; the list is cut for the screen here).
    void setPaths(const QStringList &paths);
    QStringList paths() const { return m_paths; }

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
    QLabel *m_text, *m_files;
    QPushButton *m_delete, *m_keep;
};

} // namespace jd
