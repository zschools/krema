// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 Krema Contributors

#include "dockcontextmenu.h"

#include "backgroundapps.h"
#include "desktopactions.h"
#include "dockactions.h"
#include "dockmodel.h"
#include "krema.h"
#include "notificationtracker.h"
#include "platform/waylanddockplatform.h"

#include <KLocalizedString>

#include <QApplication>
#include <QCursor>
#include <QGuiApplication>
#include <QIcon>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QUrl>
#include <QWindow>

namespace krema
{

DockContextMenu *DockContextMenu::s_pending = nullptr;

DockContextMenu::DockContextMenu(DockModel *model, DockActions *actions, NotificationTracker *tracker, KremaSettings *settings, QObject *parent)
    : QObject(parent)
    , m_model(model)
    , m_actions(actions)
    , m_tracker(tracker)
    , m_settings(settings)
{
}

DockContextMenu::~DockContextMenu()
{
    dropPending();
}

namespace
{

QMenu *createMenu()
{
    auto *menu = new QMenu();
    menu->setAttribute(Qt::WA_DeleteOnClose);

    // No item-name header: the menu starts directly with the item's
    // actions (fork preference, kept over upstream's bold header).
    return menu;
}

} // namespace

void DockContextMenu::showForTask(int index)
{
    if (index >= 0 && index == m_model->trashIndex()) {
        showForTrash();
        return;
    }

    const bool background = m_model->backgroundRow(index) >= 0;
    const QModelIndex idx = background ? m_model->items()->index(index, 0) : m_model->taskModelIndex(index);
    if (!idx.isValid()) {
        return;
    }

    const bool isWindow = idx.data(tasks::roles().IsWindow).toBool();

    QMenu *menu = createMenu();
    // Group parents report their first window's launcher URL.
    const QUrl launcherUrl = idx.data(tasks::roles().LauncherUrlWithoutIcon).toUrl();
    addDesktopActions(menu, launcherUrl);
    // Rows change while the menu is open, so no action keeps the index.
    addPinAction(menu, m_model->isPinned(index), launcherUrl);

    // New Instance
    const QVariantList windows = m_model->windowIds(index);
    menu->addAction(QIcon::fromTheme(QStringLiteral("list-add")), i18nc("@action:inmenu", "New Instance"), this, [this, windows, background, launcherUrl]() {
        if (background) {
            launchApplication(launcherUrl);
        } else {
            m_actions->newInstance(m_model->findItem(windows, launcherUrl));
        }
    });

    // Clear Notifications (only when badges are present)
    if (m_tracker != nullptr) {
        const QString appId = m_model->appId(index);
        if (!appId.isEmpty() && m_tracker->unreadCount(appId) > 0) {
            menu->addAction(QIcon::fromTheme(QStringLiteral("edit-clear-history")), i18nc("@action:inmenu", "Clear Notifications"), this, [this, appId]() {
                m_tracker->clearUnreadNotifications(appId);
            });
        }
    }

    // About / Quit come first in the footer: they occupy the slot Close
    // used to have, right after the task actions. Krema Settings follows
    // (named after Krema, as the other entries are about the app; icons
    // cover most of the dock, so its empty space alone is hard to hit),
    // and Close is the very last item in the menu.
    menu->addSeparator();
    menu->addAction(QIcon::fromTheme(QStringLiteral("help-about")), i18nc("@action:inmenu", "About Krema"), this, [this]() {
        Q_EMIT aboutRequested();
    });
    menu->addAction(QIcon::fromTheme(QStringLiteral("application-exit")), i18nc("@action:inmenu", "Quit"), qApp, &QApplication::quit);
    menu->addAction(QIcon::fromTheme(QStringLiteral("configure")), i18nc("@action:inmenu", "Krema Settings..."), this, [this]() {
        Q_EMIT settingsRequested();
    });

    // Close (only for running windows), kept last in the menu. A task
    // with several windows first lists each window's title: activating an
    // entry raises that window, and the close action becomes Close All.
    // Rows change while the menu is open, so entries resolve the item
    // again at click time from the captured window ids.
    if (isWindow && !background) {
        menu->addSeparator();
        const auto tasksModel = m_model->tasks();
        const int childCount = tasksModel.rowCount(idx);
        if (childCount > 1) {
            const int maxLength = m_settings != nullptr ? m_settings->windowTitleMaxLength() : 60;
            for (int child = 0; child < childCount; ++child) {
                const QModelIndex childIdx = tasksModel.index(child, 0, idx);
                QString title = childIdx.data(Qt::DisplayRole).toString();
                if (maxLength > 0 && title.length() > maxLength) {
                    title = title.left(maxLength) + QStringLiteral("…");
                }
                menu->addAction(childIdx.data(Qt::DecorationRole).value<QIcon>(), title, this, [this, windows, child]() {
                    m_actions->activateChildWindow(m_model->findItem(windows, {}), child);
                });
            }
            menu->addSeparator();
            menu->addAction(QIcon::fromTheme(QStringLiteral("window-close")), i18nc("@action:inmenu", "Close All"), this, [this, windows]() {
                m_actions->closeAllTasks(m_model->findItem(windows, {}));
            });
        } else {
            menu->addAction(QIcon::fromTheme(QStringLiteral("window-close")), i18nc("@action:inmenu", "Close"), this, [this, windows]() {
                m_actions->closeTask(m_model->findItem(windows, {}));
            });
        }
    }

    m_currentIndex = index;
    m_switchArmed = false;
    if (background) {
        // Before popup(), which closes the preview: its hold may be the only one.
        m_model->backgroundApps()->hold(menu, launcherUrl);
        connect(menu, &QMenu::aboutToHide, m_model->backgroundApps(), [menu, apps = m_model->backgroundApps()] {
            apps->hold(menu, {});
        });
    }
    popup(menu, QCursor::pos(), [this, windows, launcherUrl]() {
        const int item = m_model->findItem(windows, launcherUrl);
        // A pinned app keeps its item when its last window closes, but the menu
        // is about the window.
        return item >= 0 && (windows.isEmpty() || !m_model->windowIds(item).isEmpty());
    });
}

void DockContextMenu::addSettingsAction(QMenu *menu)
{
    // Icons cover most of the dock, so its empty space alone is hard to hit.
    // Named after Krema, as the other entries are about the item.
    menu->addSeparator();
    menu->addAction(QIcon::fromTheme(QStringLiteral("configure")), i18nc("@action:inmenu", "Krema Settings..."), this, [this]() {
        Q_EMIT settingsRequested();
    });
}

void DockContextMenu::showForTrash()
{
    TrashManager *trash = m_model->trash();
    QMenu *menu = createMenu();

    menu->addAction(QIcon::fromTheme(QStringLiteral("document-open-folder")), i18nc("@action:inmenu", "Open"), trash, &TrashManager::openTrash);

    QAction *empty = menu->addAction(QIcon::fromTheme(QStringLiteral("trash-empty")), i18nc("@action:inmenu", "Empty Trash"), trash, &TrashManager::emptyTrash);
    empty->setEnabled(!trash->isEmpty());

    addSettingsAction(menu);
    popup(menu, QCursor::pos(), [this]() {
        return m_model->trashIndex() >= 0;
    });
}

void DockContextMenu::showForApplication(const KService::Ptr &service, QWindow *parentWindow, const QPoint &pos)
{
    const QUrl launcherUrl(QStringLiteral("applications:") + service->menuId());
    const bool pinned = m_model->tasks().launcherPosition(launcherUrl) != -1;

    QMenu *menu = createMenu();
    addDesktopActions(menu, launcherUrl);
    addPinAction(menu, pinned, launcherUrl);

    // The popup belongs to the window the application was picked in.
    menu->winId();
    menu->windowHandle()->setTransientParent(parentWindow);
    popup(menu, pos);
}

void DockContextMenu::addDesktopActions(QMenu *menu, const QUrl &launcherUrl)
{
    // Desktop entry actions (e.g. "New Private Window"), placed like Plasma's
    // task manager. Each action is captured by value together with its
    // KService, so it launches the right application even if task rows change
    // while the menu is open.
    const QList<KServiceAction> appActions = desktopActions(launcherUrl);
    if (appActions.isEmpty()) {
        return;
    }
    for (const KServiceAction &action : appActions) {
        if (action.isSeparator()) {
            menu->addSeparator();
            continue;
        }
        // Desktop files use plain text; '&' is not a mnemonic marker.
        QString text = action.text();
        text.replace(QLatin1Char('&'), QLatin1String("&&"));
        menu->addAction(QIcon::fromTheme(action.icon()), text, this, [this, action]() {
            launchDesktopAction(action);
            Q_EMIT desktopActionLaunched();
        });
    }
    menu->addSeparator();
}

void DockContextMenu::addPinAction(QMenu *menu, bool pinned, const QUrl &launcherUrl)
{
    if (pinned) {
        menu->addAction(QIcon::fromTheme(QStringLiteral("window-unpin")), i18nc("@action:inmenu", "Unpin from Dock"), this, [this, launcherUrl]() {
            m_actions->removeLauncher(launcherUrl);
        });
    } else {
        menu->addAction(QIcon::fromTheme(QStringLiteral("window-pin")), i18nc("@action:inmenu", "Pin to Dock"), this, [this, launcherUrl]() {
            m_actions->addLauncher(launcherUrl);
        });
    }
}

void DockContextMenu::showForDock()
{
    auto *menu = new QMenu();
    menu->setAttribute(Qt::WA_DeleteOnClose);
    menu->addAction(QIcon::fromTheme(QStringLiteral("configure")), i18nc("@action:inmenu", "Settings..."), this, [this]() {
        Q_EMIT settingsRequested();
    });

    // Standard KDE actions
    menu->addSeparator();
    menu->addAction(QIcon::fromTheme(QStringLiteral("help-about")), i18nc("@action:inmenu", "About Krema"), this, [this]() {
        Q_EMIT aboutRequested();
    });
    menu->addSeparator();
    menu->addAction(QIcon::fromTheme(QStringLiteral("application-exit")), i18nc("@action:inmenu", "Quit Krema"), qApp, &QApplication::quit);

    // No task is attached to this menu: a right-click switch out of it
    // must never resolve to a task index.
    m_currentIndex = -1;
    m_switchArmed = false;
    popup(menu, QCursor::pos());
}

void DockContextMenu::popup(QMenu *menu, const QPoint &pos, const std::function<bool()> &isCurrent)
{
    // Open before popup(): the popup grab makes QtWayland send the dock a
    // synthetic leave, which QML must already see as part of the menu hold.
    // Also drives the interaction lock (dock stays visible while menu is open).
    setOpen(true);
    m_activeMenu = menu;
    // While the menu holds the popup grab, a click outside it is consumed
    // by Qt just to dismiss the menu and never reaches the dock. Watch for
    // a right-click on another dock icon so the menu can switch straight
    // to that icon instead of making the user click twice (eventFilter).
    qApp->installEventFilter(this);
    connect(menu, &QMenu::aboutToHide, this, [this]() {
        setOpen(false);
        if (s_pending != this) {
            qApp->removeEventFilter(this);
        }
        m_activeMenu = nullptr;
        if (m_switchArmed) {
            m_switchArmed = false;
            const QPointF point = m_switchPoint;
            const int previousIndex = m_currentIndex;
            // Queued: the new menu must only pop up once this menu's grab
            // has been fully released.
            QMetaObject::invokeMethod(this, [this, point, previousIndex]() {
                Q_EMIT switchRequested(point.x(), point.y(), previousIndex);
            }, Qt::QueuedConnection);
        }
    });

    if (s_pending == this) {
        dropPending(); // replaced: stays open
    } else {
        cancelAnyPending();
    }
    const QWindow *focus = QGuiApplication::focusWindow();
    if (!focus || focus->isVisible()) {
        menu->popup(pos);
        return;
    }
    // A window that is off the screen still counts as focused: the app menu,
    // closed by the press of this very click. Qt is about to hear that the
    // application is inactive, and then closes every popup. Let that pass.
    m_pendingMenu = menu;
    s_pending = this;
    qApp->installEventFilter(this);
    // Not called once the menu is deleted, which dropPending() does.
    afterCompositorCaughtUp(menu, [this, menu, pos, isCurrent]() {
        if (isCurrent && !isCurrent()) {
            cancelPending();
            return;
        }
        m_pendingMenu = nullptr;
        dropPending();
        // dropPending() removed the event filter popup() installed for the
        // fork's right-click menu switching; the menu is about to show.
        qApp->installEventFilter(this);
        menu->popup(pos);
    });
}

void DockContextMenu::dropPending()
{
    if (s_pending != this) {
        return;
    }
    s_pending = nullptr;
    qApp->removeEventFilter(this);
    delete m_pendingMenu;
}

void DockContextMenu::cancelPending()
{
    if (s_pending == this) {
        dropPending();
        setOpen(false);
    }
}

void DockContextMenu::cancelAnyPending()
{
    if (s_pending) {
        s_pending->cancelPending();
    }
}

void DockContextMenu::setDockWindow(QWindow *window)
{
    m_dockWindow = window;
}

bool DockContextMenu::eventFilter(QObject *watched, QEvent *event)
{
    // Installed while a menu is open or pending.
    //
    // Fork: while the menu holds the popup grab, a right-click on another
    // dock icon is consumed by Qt just to dismiss the menu. Remember it so
    // the clicked icon's menu can open in its place (switchRequested).
    if (event->type() == QEvent::MouseButtonPress && m_activeMenu && m_dockWindow) {
        auto *mouseEvent = static_cast<QMouseEvent *>(event);
        if (mouseEvent->button() == Qt::RightButton) {
            const QPoint globalPos = mouseEvent->globalPosition().toPoint();
            const bool insideMenu = m_activeMenu->geometry().contains(globalPos);
            if (!insideMenu && m_dockWindow->geometry().contains(globalPos)) {
                m_switchPoint = QPointF(globalPos - m_dockWindow->geometry().topLeft());
                m_switchArmed = true;
            }
        }
    }
    // Upstream: while a menu is pending, the user has moved on: a menu would
    // cover the result, and while it counts as open the dock does not follow
    // the pointer. Seen here before any window, of whichever dock, gets it.
    switch (event->type()) {
    case QEvent::KeyPress:
        if (static_cast<QKeyEvent *>(event)->isAutoRepeat()) {
            break; // the key that asked for the menu is still down
        }
        [[fallthrough]];
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick:
    case QEvent::TouchBegin:
    case QEvent::TabletPress:
        if (watched->isWindowType()) { // not passed on by a window to its items
            cancelPending();
        }
        break;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

bool DockContextMenu::isOpen() const
{
    return m_open;
}

void DockContextMenu::setOpen(bool open)
{
    if (m_open == open) {
        return;
    }
    m_open = open;
    Q_EMIT openChanged();
}

} // namespace krema
