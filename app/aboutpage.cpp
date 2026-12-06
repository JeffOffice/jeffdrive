#include "aboutpage.h"

#include "pagekit.h"
#include "updatecheck.h"

#include "app/icons.h"
#include "app/plaintext.h"
#include "app/settings.h"
#include "app/updater.h"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QEvent>
#include <QFile>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QSysInfo>
#include <QStandardItemModel>
#include <QTabBar>
#include <QTableView>
#include <QVBoxLayout>

// (a static library's resources are linked in by name, from the global namespace)
static void initAboutResources() { Q_INIT_RESOURCE(app); }

namespace jd {

namespace {

QString resourceText(const QString &file)
{
    initAboutResources();
    QFile f(QStringLiteral(":/licenses/") + file);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
}

QString systemName()
{
    const QString kernel = QSysInfo::kernelType();
    if (kernel == QLatin1String("linux")) return QStringLiteral("Linux");
    if (kernel == QLatin1String("winnt")) return QStringLiteral("Windows");
    if (kernel == QLatin1String("darwin")) return QStringLiteral("macOS");
    return kernel;
}

QString thisSystem()
{
    const QString kernel = QSysInfo::kernelType();
    return kernel == QLatin1String("winnt") ? QStringLiteral("windows") : kernel == QLatin1String("darwin") ? QStringLiteral("macos") : kernel;
}

} // namespace

bool Component::shipsOn(const QString &system) const { return platforms.isEmpty() || platforms.contains(system); }

bool Component::shipsHere() const { return shipsOn(thisSystem()); }

QList<Component> aboutComponents(QString *problem)
{
    auto fail = [&](const QString &why) {
        if (problem) *problem = why;
        return QList<Component>();
    };
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(resourceText(QStringLiteral("manifest.json")).toUtf8(), &err);
    if (doc.isNull()) return fail(QStringLiteral("manifest.json: ") + err.errorString());
    QList<Component> all;
    for (const QJsonValue &v : doc.object().value(QLatin1String("components")).toArray()) {
        const QJsonObject o = v.toObject();
        Component c;
        c.id = o.value(QLatin1String("id")).toString();
        c.name = o.value(QLatin1String("name")).toString();
        c.version = o.value(QLatin1String("version")).toString();
        if (c.version == QLatin1String("@QT@")) c.version = QStringLiteral(QT_VERSION_STR);
        c.license = o.value(QLatin1String("license")).toString();
        c.textFile = o.value(QLatin1String("text")).toString();
        c.fetch = o.value(QLatin1String("fetch")).toString();
        c.versionVar = o.value(QLatin1String("versionVar")).toString();
        c.notices = o.value(QLatin1String("notices")).toString();
        c.textSource = o.value(QLatin1String("textSource")).toString();
        c.partOf = o.value(QLatin1String("partOf")).toString();
        for (const QJsonValue &p : o.value(QLatin1String("platforms")).toArray()) c.platforms << p.toString();
        for (const QJsonValue &m : o.value(QLatin1String("modules")).toArray()) c.modules << m.toString();
        if (c.id.isEmpty() || c.name.isEmpty()) return fail(QStringLiteral("manifest.json: a component has no id or name"));
        all << c;
    }
    if (problem) problem->clear();
    return all;
}

QStringList pendingNotices(const QList<Component> &all)
{
    QStringList ids;
    for (const Component &c : all)
        if (c.shipsHere() && c.notices == QLatin1String("pending")) ids << c.id;
    return ids;
}

QString componentText(const Component &c)
{
    QStringList parts;   // (a text file named "A+B" is shown as A, the separator, then B, so no third copy is kept)
    for (const QString &name : c.textFile.split(QLatin1Char('+'), Qt::SkipEmptyParts)) parts << resourceText(name);
    return parts.join(licenseSeparator());
}

QString repositoryLicenseText() { return resourceText(QStringLiteral("LICENSE")); }

QString additionalTermsText() { return resourceText(QStringLiteral("ADDITIONAL-TERMS.md")); }

QString licenseSeparator() { return QStringLiteral("\n\n") + QString(72, QLatin1Char('=')) + QStringLiteral("\n\n"); }

AboutPage::AboutPage(QWidget *parent) : QWidget(parent)
{
    onWindowColor(this);
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(32, 28, 32, 0);
    outer->setSpacing(10);
    outer->addWidget(titleLabel(tr("About"), this, 20));

    auto *scroll = new QScrollArea(this);
    scroll->setObjectName(QStringLiteral("aboutScroll"));
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->setAccessibleName(tr("About JeffDrive"));
    outer->addWidget(scroll, 1);
    auto *content = new QWidget;
    content->setAutoFillBackground(false);
    scroll->setWidget(content);
    auto *v = new QVBoxLayout(content);
    v->setContentsMargins(0, 8, 14, 24);
    v->setSpacing(10);

    // the version, and what a support request needs
    auto *card = new Card(content);
    auto *cl = new QHBoxLayout(card);
    cl->setContentsMargins(16, 14, 16, 14);
    auto *lines = new QVBoxLayout;
    lines->setSpacing(2);
    QLabel *ver = plainLabel(versionLine(), card, "aboutVersion");
    QFont f = ver->font();
    f.setPixelSize(16);
    f.setWeight(QFont::DemiBold);
    ver->setFont(f);
    QLabel *sys = plainLabel(systemLine(), card, "aboutSystem");
    m_muted << sys;
    lines->addWidget(ver);
    lines->addWidget(sys);
    // Updates: the JeffOffice check, with its own words and its own settings (the automatic check, and the Beta channel).
    auto *updates = new QHBoxLayout;
    updates->setSpacing(10);
    auto *check = new QPushButton(QCoreApplication::translate("AboutPageText", "Check for Updates"), card);
    check->setObjectName(QStringLiteral("aboutCheckUpdates"));
    check->setCursor(Qt::PointingHandCursor);
    connect(check, &QPushButton::clicked, this, [this] { checkForUpdatesNow(window()); });
    m_autoUpdates = new QCheckBox(QCoreApplication::translate("AboutPageText", "Check for updates automatically"), card);
    m_autoUpdates->setObjectName(QStringLiteral("aboutAutoUpdates"));
    connect(m_autoUpdates, &QCheckBox::toggled, this, [](bool on) { jp::Settings::get().setValue(QStringLiteral("updates/auto"), on); });
    updates->addWidget(check);
    updates->addWidget(m_autoUpdates);
    updates->addStretch(1);
    m_betaUpdates = new QCheckBox(QCoreApplication::translate("Dialogs", "Get beta versions (early builds for testing)"), card);
    m_betaUpdates->setObjectName(QStringLiteral("aboutBetaUpdates"));
    const QString betaAbout = QCoreApplication::translate("Dialogs", "Beta versions arrive before the regular ones and may have rough edges. "
                                                                    "Leave this off to get only the regular versions.");
    m_betaUpdates->setToolTip(jp::plainToolTip(betaAbout));
    m_betaUpdates->setAccessibleDescription(betaAbout);
    connect(m_betaUpdates, &QCheckBox::toggled, this, [](bool on) { jp::Updater::setBetaChannel(on); });
    lines->addSpacing(6);
    lines->addLayout(updates);
    lines->addWidget(m_betaUpdates);
    showUpdateSettings();
    cl->addLayout(lines, 1);
    auto *copy = new QPushButton(tr("Copy"), card);
    copy->setObjectName(QStringLiteral("aboutCopy"));
    copy->setAccessibleName(tr("Copy the version information"));
    copy->setToolTip(tr("Copy the version information, to paste into a support request"));
    connect(copy, &QPushButton::clicked, this, [ver, sys] { QApplication::clipboard()->setText(ver->text() + QLatin1Char('\n') + sys->text()); });
    cl->addWidget(copy, 0, Qt::AlignVCenter);
    v->addWidget(card);

    // the license
    v->addSpacing(8);
    v->addWidget(sectionHeading(tr("License"), content, "aboutLicenseHeading"));
    v->addWidget(plainLabel(tr("Copyright \u00A9 2026 JeffOffice LLC."), content, "aboutCopyright"));
    QLabel *sentence = plainLabel(tr("JeffDrive is free software under the GNU General Public License, version 3, with the Additional Terms that section 7 of the license allows. "
                                     "It comes with ABSOLUTELY NO WARRANTY; see the license for details."),
                                  content, "aboutLicenseSentence");
    sentence->setWordWrap(true);
    v->addWidget(sentence);
    QLabel *independent = plainLabel(tr("JeffDrive is an independent open-source project. It is not affiliated with, endorsed by, or supported by any other software company. "
                                        "Product names are trademarks of their owners."),
                                     content, "aboutIndependence");
    independent->setWordWrap(true);
    m_muted << independent;
    v->addWidget(independent);
    auto *choice = new QTabBar(content);
    choice->setObjectName(QStringLiteral("aboutLicenseChoice"));
    choice->setAccessibleName(tr("Which text to show"));
    choice->setExpanding(false);
    choice->setDrawBase(false);
    choice->setFocusPolicy(Qt::StrongFocus);
    choice->addTab(tr("License"));
    choice->addTab(tr("Additional Terms"));
    choice->setTabToolTip(0, tr("The GNU General Public License, version 3"));
    choice->setTabToolTip(1, tr("The Additional Terms that section 7 of the license allows"));
    v->addWidget(choice, 0, Qt::AlignLeft);
    auto *license = new QPlainTextEdit(content);
    license->setObjectName(QStringLiteral("aboutLicenseText"));
    license->setReadOnly(true);
    license->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    license->setAccessibleName(tr("License text"));
    license->setPlainText(repositoryLicenseText());
    license->setFixedHeight(220);
    v->addWidget(license);
    connect(choice, &QTabBar::currentChanged, license, [license](int i) { license->setPlainText(i == 1 ? additionalTermsText() : repositoryLicenseText()); });

    // the parts made by others
    v->addSpacing(8);
    v->addWidget(sectionHeading(tr("Open-source parts"), content, "aboutPartsHeading"));
    QLabel *intro = plainLabel(tr("JeffDrive is built from the parts below. Select one to read its license."), content, "aboutPartsIntro");
    m_muted << intro;
    v->addWidget(intro);
    auto *table = new QTableView(content);
    table->setObjectName(QStringLiteral("aboutParts"));
    table->setAccessibleName(tr("Open-source parts"));
    auto *model = new QStandardItemModel(0, 3, table);
    model->setHorizontalHeaderLabels({tr("Name"), tr("Version"), tr("License")});
    for (const Component &c : aboutComponents()) {
        if (!c.shipsHere()) continue;
        QList<QStandardItem *> row{new QStandardItem(c.name), new QStandardItem(c.version), new QStandardItem(c.license)};
        row[0]->setData(c.id, Qt::UserRole);
        // (the names Qt's records give are long; a cell the column cannot hold is cut, and the whole text is in its tip)
        for (QStandardItem *item : row) if (!item->text().isEmpty()) item->setToolTip(jp::plainToolTip(item->text()));
        model->appendRow(row);
    }
    table->setModel(model);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setShowGrid(false);
    table->setWordWrap(false);
    table->setTextElideMode(Qt::ElideRight);
    table->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    table->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    table->verticalHeader()->hide();
    table->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    table->verticalHeader()->setDefaultSectionSize(36);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table->horizontalHeader()->setHighlightSections(false);
    table->horizontalHeader()->setSectionsClickable(false);
    table->horizontalHeader()->setStretchLastSection(false);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    // (version and license fit their text, but no more than a fixed width: Qt's records give some very long ones, cut, with the whole text in the tip)
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Interactive);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Interactive);
    table->setFocusPolicy(Qt::StrongFocus);
    styleTable(table);
    for (int col : {1, 2}) {
        int need = table->horizontalHeader()->fontMetrics().horizontalAdvance(model->headerData(col, Qt::Horizontal).toString());
        for (int r = 0; r < model->rowCount(); ++r) need = qMax(need, table->fontMetrics().horizontalAdvance(model->index(r, col).data().toString()));
        table->horizontalHeader()->resizeSection(col, qMin(need + 22, 200));   // (10 pixels each side, from the style sheet)
    }
    table->setFixedHeight(table->horizontalHeader()->sizeHint().height() + model->rowCount() * 36 + 2);
    v->addWidget(table);
    if (!pendingNotices(aboutComponents()).isEmpty()) {
        QLabel *note = plainLabel(tr("Qt includes other open-source code with its own notices. The full list will be added with the installers."), content,
                                  "aboutNotices");
        note->setWordWrap(true);
        m_muted << note;
        v->addWidget(note);
    }
    auto *text = new QPlainTextEdit(content);
    text->setObjectName(QStringLiteral("aboutPartText"));
    text->setReadOnly(true);
    text->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    text->setAccessibleName(tr("License text of the selected part"));
    text->setPlaceholderText(tr("The license of the selected part is shown here."));
    text->setFixedHeight(220);
    v->addWidget(text);
    v->addStretch(1);
    connect(table->selectionModel(), &QItemSelectionModel::currentRowChanged, this, [text, model](const QModelIndex &now) {
        QString shown;
        if (now.isValid()) {
            const QString id = model->item(now.row(), 0)->data(Qt::UserRole).toString();
            for (const Component &c : aboutComponents())
                if (c.id == id) shown = componentText(c);
        }
        text->setPlainText(shown);
    });
    recolor();
}

QString AboutPage::versionLine() { return tr("JeffDrive %1").arg(QCoreApplication::applicationVersion()); }

QString AboutPage::systemLine() { return tr("Qt %1 on %2 %3").arg(QStringLiteral(QT_VERSION_STR), systemName(), QSysInfo::buildCpuArchitecture()); }

void AboutPage::selectComponent(const QString &id)
{
    auto *table = findChild<QTableView *>(QStringLiteral("aboutParts"));
    for (int i = 0; table && i < table->model()->rowCount(); ++i)
        if (table->model()->index(i, 0).data(Qt::UserRole).toString() == id) table->setCurrentIndex(table->model()->index(i, 0));
}

void AboutPage::recolor()
{
    onWindowColor(this);
    if (auto *s = findChild<QScrollArea *>(QStringLiteral("aboutScroll")))
        if (s->widget()) onWindowColor(s->widget());
    for (QWidget *w : m_muted) setColor(w, jp::uiMuted());
    for (QTableView *t : findChildren<QTableView *>()) styleTable(t);
}

void AboutPage::showUpdateSettings()
{
    jp::Settings::get().sync();   // a choice made meanwhile counts
    const QSignalBlocker a(m_autoUpdates), b(m_betaUpdates);
    m_autoUpdates->setChecked(jp::Updater::checksOnStartup());
    m_betaUpdates->setChecked(jp::Updater::betaChannel());
}

void AboutPage::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    showUpdateSettings();
    recolor();
}

void AboutPage::changeEvent(QEvent *e)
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
