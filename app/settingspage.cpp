#include "settingspage.h"

#include "appsettings.h"
#include "autostart.h"
#include "driveconfig.h"
#include "drivestab.h"
#include "pagekit.h"
#include "retentionmodel.h"

#include "app/icons.h"

#include <QCheckBox>
#include <QCoreApplication>
#include <QComboBox>
#include <QEvent>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QScrollArea>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QVBoxLayout>

namespace jd {

namespace {

constexpr quint64 kKB = 1024, kMB = 1024 * 1024;
constexpr int kLabelWidth = 150;

QString say(const char *text) { return QCoreApplication::translate("jd::SettingsPage", text); }

// The same words in each place that says when a change applies.
QString nextStart() { return say("Takes effect the next time JeffDrive starts."); }

QScrollArea *scrolling(QWidget *content)
{
    auto *s = new QScrollArea;
    s->setFrameShape(QFrame::NoFrame);
    s->setWidgetResizable(true);
    s->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    s->viewport()->setAutoFillBackground(false);
    content->setAutoFillBackground(false);
    s->setWidget(content);
    return s;
}

} // namespace

SettingsPage::SettingsPage(AppSettings *settings, Autostart *autostart, QWidget *parent)
    : QWidget(parent), m_settings(settings), m_autostart(autostart), m_tabs(new QTabWidget(this))
{
    onWindowColor(this);
    auto *v = new QVBoxLayout(this);
    v->setContentsMargins(32, 28, 32, 28);
    v->setSpacing(10);
    v->addWidget(titleLabel(say("Settings"), this, 20));
    m_tabs->setObjectName(QStringLiteral("settingsTabs"));
    m_tabs->tabBar()->setAccessibleName(say("Settings sections"));
    m_tabs->setStyleSheet(QStringLiteral("QTabWidget::pane { border: 0; background: transparent; }"));   // (the cards sit on the window, not in a frame)
    v->addWidget(m_tabs, 1);
    addTab(QStringLiteral("general"), say("General"), scrolling(buildGeneral()));
    addTab(QStringLiteral("syncing"), say("Syncing"), scrolling(buildSyncing()));
    addTab(QStringLiteral("leaveout"), say("Leave Out"), scrolling(buildLeaveOut()));
    connect(m_settings, &AppSettings::leaveOutChanged, this, [this] { showLeaveOut(); });
    connect(m_settings, &AppSettings::proxyPasswordSaved, this, [this](bool ok, const QString &reason) {
        if (ok) {
            if (!m_passwordEdited) m_password->clear();   // (what is kept is not kept on the screen)
            m_password->setPlaceholderText(m_settings->proxyPasswordSet() ? say("Saved in the password store") : say("Optional"));
            return;
        }
        m_proxyProblem->setText(reason);
        m_proxyProblem->show();
    });
    refresh();
    recolor();
}

void SettingsPage::addTab(const QString &key, const QString &title, QWidget *content)
{
    if (!content) return;   // (a tab with nothing on it is not in the bar)
    m_tabs->addTab(content, title);
    m_keys << key;
}

QStringList SettingsPage::tabKeys() const { return m_keys; }

QStringList SettingsPage::tabTitles() const
{
    QStringList t;
    for (int i = 0; i < m_tabs->count(); ++i) t << m_tabs->tabText(i);
    return t;
}

QString SettingsPage::currentTab() const { return m_keys.value(m_tabs->currentIndex()); }

void SettingsPage::showTab(const QString &key)
{
    const int i = m_keys.indexOf(key);
    if (i >= 0) m_tabs->setCurrentIndex(i);
}

void SettingsPage::setConnectionSource(std::function<std::optional<ConnectionInfo>()> source)
{
    m_connectionSource = std::move(source);
    if (m_drives) m_drives->setConnection(m_connectionSource ? m_connectionSource() : std::nullopt);
}

void SettingsPage::setConnectionRecord(std::shared_ptr<ConnectionRecord> record)
{
    if (m_record) m_record->setOnChange(nullptr);
    m_record = std::move(record);
    if (!m_record) {
        setConnectionSource(nullptr);
        return;
    }
    setConnectionSource([r = m_record] { return r->last(); });
    // (queued: the record changes on a transfer's own thread, and the label belongs to this one)
    m_record->setOnChange([this] { QMetaObject::invokeMethod(this, [this] { if (m_drives) m_drives->setConnection(m_connectionSource ? m_connectionSource() : std::nullopt); }, Qt::QueuedConnection); });
}

SettingsPage::~SettingsPage()
{
    if (m_record) m_record->setOnChange(nullptr);   // (returns when no call of it is still running)
}

void SettingsPage::setDriveSource(std::function<std::optional<DriveConfig>()> source)
{
    m_driveSource = std::move(source);
    updateDrives();
}

void SettingsPage::showDisconnectProblem(const QString &problem)
{
    if (m_drives) m_drives->showDisconnectProblem(problem);
}

void SettingsPage::setRetentionModel(RetentionModel *model)
{
    if (m_retention == model) return;
    if (m_retention && m_drives) {   // (the old model and the tab let go of each other)
        m_retention->disconnect(m_drives);
        m_drives->disconnect(m_retention);
    }
    m_retention = model;
    wireRetention();
}

// The Drives tab and the retention model talk through here; the tab never sees the model.
void SettingsPage::wireRetention()
{
    if (!m_drives) return;
    m_drives->disconnect(this);   // (the tab's signals to the page, each made again below)
    connect(m_drives, &DrivesTab::openFolderRequested, this, &SettingsPage::openFolderRequested);
    connect(m_drives, &DrivesTab::disconnectConfirmed, this, &SettingsPage::disconnectRequested);
    if (!m_retention) {
        m_drives->setRetention(RetentionView());
        return;
    }
    RetentionModel *model = m_retention;
    DrivesTab *tab = m_drives;
    connect(tab, &DrivesTab::retentionRefreshRequested, model, &RetentionModel::refresh);
    connect(tab, &DrivesTab::retentionChosen, model, &RetentionModel::choose);
    connect(tab, &DrivesTab::retentionUndoRequested, model, &RetentionModel::undo);
    connect(tab, &DrivesTab::cleanupCheckRequested, model, &RetentionModel::checkCleanup);
    connect(tab, &DrivesTab::retireRequested, model, &RetentionModel::retireComputer);
    connect(model, &RetentionModel::cleanupChanged, tab, &DrivesTab::setCleanup);
    connect(model, &RetentionModel::changed, tab, &DrivesTab::setRetention);
    connect(model, &RetentionModel::failed, tab, &DrivesTab::showRetentionProblem);
    if (tab->isVisible()) model->refresh();
}

void SettingsPage::updateDrives()
{
    const std::optional<DriveConfig> drive = m_driveSource ? m_driveSource() : std::nullopt;
    if (!drive || !driveIsPlaced(*drive)) {   // (a tab with nothing on it is not in the bar)
        removeTab(QStringLiteral("drives"));
        return;
    }
    if (m_drives) {
        m_drives->setDrive(*drive);
        m_drives->setConnection(m_connectionSource ? m_connectionSource() : std::nullopt);
        return;
    }
    auto *tab = new DrivesTab(*drive);
    m_drives = tab;
    tab->setConnection(m_connectionSource ? m_connectionSource() : std::nullopt);
    wireRetention();
    addTab(QStringLiteral("drives"), say("Drives"), scrolling(tab));
    recolor();
}

void SettingsPage::removeTab(const QString &key)
{
    const int i = m_keys.indexOf(key);
    if (i < 0) return;
    QWidget *w = m_tabs->widget(i);
    m_tabs->removeTab(i);
    m_keys.removeAt(i);
    delete w;   // (the tab inside it goes too)
    if (key == QLatin1String("drives")) m_drives.clear();
}

QWidget *SettingsPage::card(QWidget *parent) { return new Card(parent); }

QLabel *SettingsPage::note(const QString &text, QWidget *parent, const char *name, bool danger)
{
    QLabel *l = plainLabel(text, parent, name);
    (danger ? m_danger : m_muted) << l;
    return l;
}

QWidget *SettingsPage::buildGeneral()
{
    auto *page = new QWidget;
    auto *v = new QVBoxLayout(page);
    v->setContentsMargins(0, 8, 0, 8);
    v->setSpacing(10);

    if (m_autostart && m_autostart->available()) {
        v->addWidget(sectionHeading(say("Startup"), page, "startupHeading"));
        QWidget *c = card(page);
        auto *cv = new QVBoxLayout(c);
        cv->setContentsMargins(14, 12, 14, 12);
        cv->setSpacing(8);
        m_autostartBox = new QCheckBox(say("Start JeffDrive when I sign in"), c);
        m_autostartBox->setObjectName(QStringLiteral("autostartCheck"));
        m_autostartBox->setAccessibleName(say("Start JeffDrive when I sign in"));
        m_autostartProblem = note(QString(), c, "autostartProblem", true);
        m_autostartProblem->hide();
        cv->addWidget(m_autostartBox);
        cv->addWidget(m_autostartProblem);
        v->addWidget(c);
        connect(m_autostartBox, &QCheckBox::clicked, this, [this](bool on) {
            QString error;
            const bool ok = m_autostart->setEnabled(on, &error);
            m_autostartProblem->setText(error);
            m_autostartProblem->setVisible(!ok);
            m_autostartBox->setChecked(m_autostart->enabled());   // (what is really there)
        });
    }

    v->addWidget(sectionHeading(say("Appearance"), page, "appearanceHeading"));
    QWidget *look = card(page);
    auto *g = new QGridLayout(look);
    g->setContentsMargins(14, 12, 14, 12);
    g->setHorizontalSpacing(12);
    g->setColumnMinimumWidth(0, kLabelWidth);
    auto *themeLabel = plainLabel(say("Theme"), look, "themeLabel");
    m_theme = new QComboBox(look);
    m_theme->setObjectName(QStringLiteral("themeCombo"));
    m_theme->setAccessibleName(say("Theme"));
    m_theme->addItem(say("Use system setting"), 0);
    m_theme->addItem(say("Light"), 1);
    m_theme->addItem(say("Dark"), 2);
    themeLabel->setBuddy(m_theme);
    g->addWidget(themeLabel, 0, 0);
    g->addWidget(m_theme, 0, 1, Qt::AlignLeft);
    g->setColumnStretch(2, 1);
    v->addWidget(look);
    connect(m_theme, &QComboBox::currentIndexChanged, this, [this](int i) {
        if (!m_applying && i >= 0) m_settings->setTheme(m_theme->itemData(i).toInt());
    });

    v->addWidget(sectionHeading(say("Notices"), page, "noticesHeading"));
    QWidget *notices = card(page);
    auto *nv = new QVBoxLayout(notices);
    nv->setContentsMargins(14, 12, 14, 12);
    m_noticeBox = new QCheckBox(say("Show a notice when a file is kept twice"), notices);
    m_noticeBox->setObjectName(QStringLiteral("conflictNoticeCheck"));
    m_noticeBox->setAccessibleName(say("Show a notice when a file is kept twice"));
    nv->addWidget(m_noticeBox);
    v->addWidget(notices);
    connect(m_noticeBox, &QCheckBox::clicked, this, [this](bool on) { m_settings->setConflictNotice(on); });

    v->addStretch(1);
    return page;
}

SettingsPage::LimitRow SettingsPage::buildLimitRow(QWidget *parent, const char *prefix, const QString &name)
{
    LimitRow r;
    const QString p = QLatin1String(prefix);
    r.mode = new QComboBox(parent);
    r.mode->setObjectName(p + QLatin1String("Mode"));
    r.mode->setAccessibleName(name);
    r.mode->addItem(say("No limit"), 0);
    r.mode->addItem(say("Limit to"), 1);
    r.value = new QSpinBox(parent);
    r.value->setObjectName(p + QLatin1String("Value"));
    r.value->setAccessibleName(prefix == QLatin1String("upload") ? say("Upload limit amount") : say("Download limit amount"));
    r.value->setRange(0, int(AppSettings::kMaxLimit / kKB));
    r.value->setKeyboardTracking(false);   // (a number typed is taken when it is finished, an arrow at once)
    r.unit = new QComboBox(parent);
    r.unit->setObjectName(p + QLatin1String("Unit"));
    r.unit->setAccessibleName(prefix == QLatin1String("upload") ? say("Upload limit unit") : say("Download limit unit"));
    r.unit->addItem(say("KB/s"), int(kKB));
    r.unit->addItem(say("MB/s"), int(kMB));
    return r;
}

QWidget *SettingsPage::buildSyncing()
{
    auto *page = new QWidget;
    auto *v = new QVBoxLayout(page);
    v->setContentsMargins(0, 8, 0, 8);
    v->setSpacing(10);

    v->addWidget(sectionHeading(say("Speed"), page, "speedHeading"));
    QWidget *speed = card(page);
    auto *g = new QGridLayout(speed);
    g->setContentsMargins(14, 12, 14, 12);
    g->setHorizontalSpacing(12);
    g->setVerticalSpacing(8);
    g->setColumnMinimumWidth(0, kLabelWidth);
    m_up = buildLimitRow(speed, "upload", say("Upload limit"));
    m_down = buildLimitRow(speed, "download", say("Download limit"));
    int row = 0;
    for (const auto &[r, text] : {std::make_pair(&m_up, say("Upload limit")), std::make_pair(&m_down, say("Download limit"))}) {
        auto *label = plainLabel(text, speed, r == &m_up ? "uploadLabel" : "downloadLabel");
        label->setBuddy(r->mode);
        auto *h = new QHBoxLayout;
        h->setSpacing(8);
        h->addWidget(r->mode);
        h->addWidget(r->value);
        h->addWidget(r->unit);
        h->addStretch(1);
        g->addWidget(label, row, 0);
        g->addLayout(h, row, 1);
        ++row;
    }
    m_speedProblem = note(QString(), speed, "speedProblem", true);
    m_speedProblem->hide();
    g->addWidget(m_speedProblem, row, 0, 1, 2);
    v->addWidget(speed);
    for (const bool up : {true, false}) {
        LimitRow &r = up ? m_up : m_down;
        connect(r.mode, &QComboBox::currentIndexChanged, this, [this, up] { applyLimit(up); });
        connect(r.value, &QSpinBox::valueChanged, this, [this, up] { applyLimit(up); });
        connect(r.unit, &QComboBox::currentIndexChanged, this, [this, up] { applyLimit(up); });
    }

    v->addWidget(sectionHeading(say("Processor"), page, "processorHeading"));
    QWidget *cpu = card(page);
    auto *cv = new QVBoxLayout(cpu);
    cv->setContentsMargins(14, 12, 14, 12);
    cv->setSpacing(6);
    m_processorBox = new QCheckBox(say("Use no more than half the processor while syncing"), cpu);
    m_processorBox->setObjectName(QStringLiteral("processorCheck"));
    m_processorBox->setAccessibleName(say("Use no more than half the processor while syncing"));
    cv->addWidget(m_processorBox);
    cv->addWidget(note(nextStart(), cpu, "processorNote"));
    v->addWidget(cpu);
    connect(m_processorBox, &QCheckBox::clicked, this, [this](bool on) { m_settings->setHalfProcessor(on); });

    v->addWidget(sectionHeading(say("Connection"), page, "connectionHeading"));
    QWidget *net = card(page);
    auto *ng = new QGridLayout(net);
    ng->setContentsMargins(14, 12, 14, 12);
    ng->setHorizontalSpacing(12);
    ng->setVerticalSpacing(8);
    ng->setColumnMinimumWidth(0, kLabelWidth);
    auto *proxyLabel = plainLabel(say("Proxy"), net, "proxyLabel");
    m_proxyMode = new QComboBox(net);
    m_proxyMode->setObjectName(QStringLiteral("proxyMode"));
    m_proxyMode->setAccessibleName(say("Proxy"));
    m_proxyMode->addItem(say("Use system setting"), int(AppSettings::ProxyMode::System));
    m_proxyMode->addItem(say("No proxy"), int(AppSettings::ProxyMode::None));
    m_proxyMode->addItem(say("Manual"), int(AppSettings::ProxyMode::Manual));
    proxyLabel->setBuddy(m_proxyMode);
    ng->setColumnStretch(1, 1);   // (the label column keeps its width; the fields below take the rest)
    ng->addWidget(proxyLabel, 0, 0);
    ng->addWidget(m_proxyMode, 0, 1, Qt::AlignLeft);

    m_proxyFields = new QWidget(net);
    auto *fg = new QGridLayout(m_proxyFields);
    fg->setContentsMargins(0, 0, 0, 0);
    fg->setHorizontalSpacing(12);
    fg->setVerticalSpacing(8);
    fg->setColumnMinimumWidth(0, kLabelWidth);
    auto field = [&](int rowNo, const QString &text, const char *name, const QString &accessible, QLineEdit *&out) {
        auto *label = plainLabel(text, m_proxyFields, (std::string(name) + "Label").c_str());
        out = new QLineEdit(m_proxyFields);
        out->setObjectName(QLatin1String(name));
        out->setAccessibleName(accessible);
        label->setBuddy(out);
        fg->addWidget(label, rowNo, 0);
        fg->addWidget(out, rowNo, 1);
    };
    field(0, say("Host"), "proxyHost", say("Proxy host"), m_host);
    field(1, say("Port"), "proxyPort", say("Proxy port"), m_port);
    field(2, say("User name"), "proxyUser", say("Proxy user name"), m_user);
    field(3, say("Password"), "proxyPassword", say("Proxy password"), m_password);
    m_host->setMinimumWidth(260);
    m_port->setMaximumWidth(90);
    m_port->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[0-9]{0,6}")), m_port));
    m_user->setPlaceholderText(say("Optional"));
    m_password->setEchoMode(QLineEdit::Password);
    fg->setColumnStretch(1, 1);
    ng->addWidget(m_proxyFields, 1, 0, 1, 2);
    m_proxyProblem = note(QString(), net, "proxyProblem", true);
    m_proxyProblem->hide();
    ng->addWidget(m_proxyProblem, 2, 0, 1, 2);
    ng->addWidget(note(nextStart(), net, "proxyNote"), 3, 0, 1, 2);
    v->addWidget(net);
    connect(m_proxyMode, &QComboBox::currentIndexChanged, this, [this] {
        m_proxyFields->setVisible(m_proxyMode->currentData().toInt() == int(AppSettings::ProxyMode::Manual));
        applyProxy();
    });
    for (QLineEdit *e : {m_host, m_port, m_user}) connect(e, &QLineEdit::editingFinished, this, [this] { applyProxy(); });
    connect(m_password, &QLineEdit::textEdited, this, [this] { m_passwordEdited = true; });
    connect(m_password, &QLineEdit::editingFinished, this, [this] { applyPassword(); });

    v->addStretch(1);
    return page;
}

QWidget *SettingsPage::buildLeaveOut()
{
    auto *page = new QWidget;
    auto *v = new QVBoxLayout(page);
    v->setContentsMargins(0, 8, 0, 8);
    v->setSpacing(10);
    v->addWidget(note(say("JeffDrive does not sync files or folders with these names on this computer."), page, "leaveOutNoteSyncs"));
    v->addWidget(note(say("Leaving a name out never deletes anything. Files already in your drive stay there."), page, "leaveOutNoteSafe"));

    QWidget *c = card(page);
    auto *cv = new QVBoxLayout(c);
    cv->setContentsMargins(14, 12, 14, 12);
    cv->setSpacing(8);
    m_leaveList = new QListWidget(c);
    m_leaveList->setObjectName(QStringLiteral("leaveOutList"));
    m_leaveList->setAccessibleName(say("Names left out"));
    m_leaveList->setSelectionMode(QAbstractItemView::SingleSelection);
    m_leaveList->setMinimumHeight(180);
    cv->addWidget(m_leaveList);

    auto *row = new QHBoxLayout;
    row->setSpacing(8);
    m_leaveField = new QLineEdit(c);
    m_leaveField->setObjectName(QStringLiteral("leaveOutField"));
    m_leaveField->setAccessibleName(say("Name to leave out"));
    m_leaveField->setPlaceholderText(say("Add a name, such as *.tmp"));
    m_leaveAdd = new QPushButton(say("Add"), c);
    m_leaveAdd->setObjectName(QStringLiteral("leaveOutAdd"));
    m_leaveAdd->setAutoDefault(false);
    row->addWidget(m_leaveField, 1);
    row->addWidget(m_leaveAdd);
    cv->addLayout(row);
    cv->addWidget(note(say("Capital and small letters must match. For example, “*.tmp” does not leave out “NOTES.TMP”."), c, "leaveOutNoteCase"));
    m_leaveProblem = note(QString(), c, "leaveOutProblem", true);
    m_leaveProblem->setWordWrap(true);
    m_leaveProblem->hide();
    cv->addWidget(m_leaveProblem);

    auto *buttons = new QHBoxLayout;
    buttons->setSpacing(8);
    m_leaveRemove = new QPushButton(say("Remove"), c);
    m_leaveRemove->setObjectName(QStringLiteral("leaveOutRemove"));
    m_leaveRemove->setAutoDefault(false);
    m_leaveRemove->setEnabled(false);
    m_leaveDefaults = new QPushButton(say("Restore Defaults"), c);
    m_leaveDefaults->setObjectName(QStringLiteral("leaveOutDefaults"));
    m_leaveDefaults->setAutoDefault(false);
    buttons->addWidget(m_leaveRemove);
    buttons->addStretch(1);
    buttons->addWidget(m_leaveDefaults);
    cv->addLayout(buttons);
    v->addWidget(c);
    v->addStretch(1);

    connect(m_leaveAdd, &QPushButton::clicked, this, [this] { addLeaveOut(); });
    connect(m_leaveField, &QLineEdit::returnPressed, this, [this] { addLeaveOut(); });
    connect(m_leaveField, &QLineEdit::textEdited, this, [this] { m_leaveProblem->hide(); });
    connect(m_leaveList, &QListWidget::currentRowChanged, this, [this](int row) { m_leaveRemove->setEnabled(row >= 0); });
    connect(m_leaveRemove, &QPushButton::clicked, this, [this] {
        QListWidgetItem *item = m_leaveList->currentItem();
        if (item) m_settings->removeLeaveOut(item->text());
    });
    connect(m_leaveDefaults, &QPushButton::clicked, this, [this] { askRestoreLeaveOutDefaults(); });
    return page;
}

void SettingsPage::showLeaveOut()
{
    if (!m_leaveList) return;
    m_leaveList->clear();
    for (const QString &n : m_settings->leaveOutNames()) {
        auto *item = new QListWidgetItem(n);   // (a name is shown as plain text, whatever it holds)
        item->setToolTip(QString());
        m_leaveList->addItem(item);
    }
    m_leaveRemove->setEnabled(false);
}

void SettingsPage::addLeaveOut()
{
    const QString name = m_leaveField->text().trimmed();
    QString reason;
    if (m_settings->addLeaveOut(name, &reason)) {
        m_leaveField->clear();
        m_leaveProblem->hide();
        return;
    }
    m_leaveProblem->setText(reason);
    m_leaveProblem->show();
}

void SettingsPage::askRestoreLeaveOutDefaults()
{
    if (m_leaveConfirm) return;
    auto *box = new QMessageBox(QMessageBox::Question, say("Restore Default Names?"),
                                say("The list goes back to the names JeffDrive starts with. Names you added come off the list. No files are deleted."),
                                QMessageBox::Yes | QMessageBox::Cancel, this);
    m_leaveConfirm = box;
    box->setObjectName(QStringLiteral("confirmLeaveOutDefaults"));
    box->setTextFormat(Qt::PlainText);
    box->button(QMessageBox::Yes)->setText(say("Restore Defaults"));
    box->button(QMessageBox::Cancel)->setText(say("Cancel"));
    box->setDefaultButton(QMessageBox::Cancel);
    box->setEscapeButton(QMessageBox::Cancel);
    box->setWindowModality(Qt::WindowModal);
    box->setAttribute(Qt::WA_DeleteOnClose);
    connect(box, &QMessageBox::finished, this, [this](int result) {
        if (result == QMessageBox::Yes) m_settings->restoreLeaveOutDefaults();
    });
    box->open();
}

void SettingsPage::showLimit(const LimitRow &row, quint64 bytes)
{
    const bool wasApplying = m_applying;
    m_applying = true;
    if (bytes == 0) {
        row.mode->setCurrentIndex(0);
    } else {
        const bool mb = bytes % kMB == 0 && bytes / kMB <= 1024;
        row.unit->setCurrentIndex(mb ? 1 : 0);
        row.value->setMaximum(mb ? 1024 : int(AppSettings::kMaxLimit / kKB));
        row.value->setValue(int(mb ? bytes / kMB : (bytes + kKB / 2) / kKB));
        row.mode->setCurrentIndex(1);
    }
    row.value->setVisible(bytes != 0);
    row.unit->setVisible(bytes != 0);
    m_applying = wasApplying;
}

void SettingsPage::applyLimit(bool upload)
{
    if (m_applying) return;
    const LimitRow &row = upload ? m_up : m_down;
    m_applying = true;
    const quint64 unit = quint64(row.unit->currentData().toInt());
    row.value->setMaximum(unit == kMB ? 1024 : int(AppSettings::kMaxLimit / kKB));   // (a bigger number is taken down to fit)
    quint64 bytes = 0;
    if (row.mode->currentIndex() == 1) {
        if (row.value->value() == 0) {   // (0 is no limit, not a limit of nothing)
            if (sender() == row.mode) {   // just chosen: begin at a sensible number
                row.unit->setCurrentIndex(1);
                row.value->setMaximum(1024);
                row.value->setValue(1);
                bytes = kMB;
            } else {
                row.mode->setCurrentIndex(0);
            }
        } else {
            bytes = quint64(row.value->value()) * unit;
        }
    }
    row.value->setVisible(row.mode->currentIndex() == 1);
    row.unit->setVisible(row.mode->currentIndex() == 1);
    m_applying = false;
    QString reason;
    const bool ok = upload ? m_settings->setUploadLimit(bytes, &reason) : m_settings->setDownloadLimit(bytes, &reason);
    m_speedProblem->setText(reason);
    m_speedProblem->setVisible(!ok);
}

void SettingsPage::showProxy()
{
    const AppSettings::Proxy p = m_settings->proxy();
    const bool wasApplying = m_applying;
    m_applying = true;
    m_proxyMode->setCurrentIndex(m_proxyMode->findData(int(p.mode)));
    m_host->setText(p.host);
    m_port->setText(p.port > 0 ? QString::number(p.port) : QString());
    m_user->setText(p.user);
    m_password->setPlaceholderText(m_settings->proxyPasswordSet() ? say("Saved in the password store") : say("Optional"));
    m_proxyFields->setVisible(p.mode == AppSettings::ProxyMode::Manual);
    m_applying = wasApplying;
}

void SettingsPage::applyProxy()
{
    if (m_applying) return;
    AppSettings::Proxy p;
    p.mode = AppSettings::ProxyMode(m_proxyMode->currentData().toInt());
    p.host = m_host->text().trimmed();
    p.port = m_port->text().toInt();
    p.user = m_user->text().trimmed();
    QString reason;
    const bool ok = m_settings->setProxy(p, &reason);
    m_proxyProblem->setText(reason);
    m_proxyProblem->setVisible(!ok);
}

void SettingsPage::applyPassword()
{
    if (!m_passwordEdited) return;
    m_passwordEdited = false;
    m_settings->setProxyPassword(m_password->text());
}

void SettingsPage::syncAutostart()
{
    if (m_autostartBox) m_autostartBox->setChecked(m_autostart->enabled());
}

void SettingsPage::refresh()
{
    const bool wasApplying = m_applying;
    m_applying = true;
    syncAutostart();
    m_theme->setCurrentIndex(m_theme->findData(m_settings->theme()));
    m_noticeBox->setChecked(m_settings->conflictNotice());
    m_processorBox->setChecked(m_settings->halfProcessor());
    m_applying = wasApplying;
    showLimit(m_up, m_settings->uploadLimit());
    showLimit(m_down, m_settings->downloadLimit());
    showProxy();
    updateDrives();
    showLeaveOut();
}

void SettingsPage::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    refresh();   // (a sign-in entry may have been made or removed since)
    recolor();
}

void SettingsPage::recolor()
{
    // (the style sheet gives a widget its colors again when it is polished, which is after the page is built: so this is done on show)
    onWindowColor(this);
    for (QScrollArea *s : findChildren<QScrollArea *>())
        if (s->widget()) onWindowColor(s->widget());
    for (QLabel *l : m_muted) setColor(l, jp::uiMuted());
    for (QLabel *l : m_danger) setColor(l, jp::uiDanger());
}

void SettingsPage::changeEvent(QEvent *e)
{
    QWidget::changeEvent(e);
    if (e->type() == QEvent::ApplicationPaletteChange || e->type() == QEvent::PaletteChange) {
        if (m_recoloring) return;
        m_recoloring = true;
        recolor();
        m_recoloring = false;
    }
}

} // namespace jd
