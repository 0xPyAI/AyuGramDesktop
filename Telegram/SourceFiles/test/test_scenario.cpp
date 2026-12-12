/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#ifdef _DEBUG

#include "test/test_runner.h"

#include "ayu/ayu_settings.h"
#include "base/unique_qptr.h"
#include "core/application.h"
#include "iv/iv_instance.h"
#include "mainwindow.h"
#include "test/test_log.h"
#include "ui/rp_widget.h"
#include "ui/widgets/separate_panel.h"
#include "window/window_controller.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QPointer>
#include <QtWidgets/QApplication>
#include <QtWidgets/QWidget>
#include <QAbstractNativeEventFilter>

#include <windows.h>

#include <map>
#include <memory>
#include <vector>

// Test branch overlay, not a part of the fix: checks which windows the
// streamer mode excludes from screen capture. It reads the display
// affinity of each window in the process, and it stops at named points
// so that an outside probe can read the same windows and capture the
// screen.

namespace Test {
namespace {

constexpr auto kNone = DWORD(0x00);
constexpr auto kExcluded = DWORD(0x11);
constexpr auto kUnknown = DWORD(0xFFFFFFFF);
constexpr auto kHoldTimeout = crl::time(45000);

struct ShowRecord {
	DWORD affinity = kUnknown;
	bool visible = false;
};

// Records the display affinity that a window has when Windows is about
// to show it, which is the last moment before it can be captured.
class ShowWatcher final : public QAbstractNativeEventFilter {
public:
	bool nativeEventFilter(
		const QByteArray &,
		void *message,
		native_event_filter_result *) override;

	[[nodiscard]] const ShowRecord *find(HWND handle) const;

private:
	std::map<HWND, ShowRecord> _records;

};

struct State {
	QString dir;
	bool startedOn = false;
	bool probe = false;
	QPointer<QWidget> mainWindow;
	QPointer<QWidget> reader;
	std::vector<QWidget*> before;
	DWORD readerSync = kUnknown;
	std::unique_ptr<Ui::SeparatePanel> panel;
	DWORD panelSync = kUnknown;
	std::unique_ptr<QWidget> plain;
	DWORD plainSync = kUnknown;
	std::unique_ptr<QWidget> holder;
	quintptr plainOldId = 0;
};

bool ShowWatcher::nativeEventFilter(
		const QByteArray &,
		void *message,
		native_event_filter_result *) {
	const auto msg = static_cast<MSG*>(message);
	if (msg->message == WM_NCDESTROY) {
		_records.erase(msg->hwnd);
		return false;
	}
	const auto showing = (msg->message == WM_SHOWWINDOW)
		? (msg->wParam != 0)
		: (msg->message == WM_WINDOWPOSCHANGING)
		? ((reinterpret_cast<WINDOWPOS*>(msg->lParam)->flags
			& SWP_SHOWWINDOW) != 0)
		: false;
	if (showing && !_records.contains(msg->hwnd)) {
		auto value = DWORD(0);
		const auto ok = GetWindowDisplayAffinity(msg->hwnd, &value);
		_records.emplace(msg->hwnd, ShowRecord{
			.affinity = ok ? value : kUnknown,
			.visible = (IsWindowVisible(msg->hwnd) != FALSE),
		});
	}
	return false;
}

const ShowRecord *ShowWatcher::find(HWND handle) const {
	const auto i = _records.find(handle);
	return (i != end(_records)) ? &i->second : nullptr;
}

[[nodiscard]] ShowWatcher &Watcher() {
	static const auto result = new ShowWatcher();
	return *result;
}

[[nodiscard]] QString Hex(quintptr value) {
	return u"0x"_q + QString::number(value, 16);
}

[[nodiscard]] quintptr Id(QWidget *widget) {
	return widget ? quintptr(widget->internalWinId()) : quintptr(0);
}

[[nodiscard]] HWND Handle(QWidget *widget) {
	return reinterpret_cast<HWND>(Id(widget));
}

[[nodiscard]] DWORD Affinity(QWidget *widget) {
	const auto handle = Handle(widget);
	auto value = DWORD(0);
	return (handle && GetWindowDisplayAffinity(handle, &value))
		? value
		: kUnknown;
}

[[nodiscard]] std::vector<QWidget*> VisibleWindows() {
	auto result = std::vector<QWidget*>();
	for (const auto widget : QApplication::topLevelWidgets()) {
		if (widget->isVisible() && widget->internalWinId()) {
			result.push_back(widget);
		}
	}
	return result;
}

[[nodiscard]] QWidget *LargestNewWindow(
		const std::vector<QWidget*> &before) {
	auto result = (QWidget*)nullptr;
	auto area = 0;
	for (const auto widget : VisibleWindows()) {
		if (ranges::contains(before, widget)) {
			continue;
		}
		const auto size = widget->size();
		if (!result || (size.width() * size.height() > area)) {
			result = widget;
			area = size.width() * size.height();
		}
	}
	return result;
}

void CheckWindow(const QString &name, QWidget *widget, bool excluded) {
	const auto expected = excluded ? kExcluded : kNone;
	const auto actual = Affinity(widget);
	Check(
		actual == expected,
		u"%1: capture affinity is %2"_q.arg(name, Hex(expected)),
		u"hwnd=%1 actual=%2"_q.arg(Hex(Id(widget)), Hex(actual)));
}

void CheckShowRecord(
		const QString &name,
		QWidget *widget,
		bool excluded) {
	const auto expected = excluded ? kExcluded : kNone;
	const auto what = u"%1: capture affinity at the first show message is %2"_q
		.arg(name, Hex(expected));
	const auto record = Watcher().find(Handle(widget));
	if (!record) {
		Skipped(
			what,
			u"hwnd=%1 no show message was seen"_q.arg(Hex(Id(widget))));
		return;
	}
	Check(
		record->affinity == expected,
		what,
		u"hwnd=%1 actual=%2 visibleThen=%3"_q.arg(
			Hex(Id(widget)),
			Hex(record->affinity),
			record->visible ? u"1"_q : u"0"_q));
}

void CheckOpened(
		const QString &name,
		QWidget *widget,
		DWORD sync,
		bool excluded) {
	const auto expected = excluded ? kExcluded : kNone;
	Check(
		sync == expected,
		u"%1: capture affinity when show() returned is %2"_q.arg(
			name,
			Hex(expected)),
		u"hwnd=%1 actual=%2"_q.arg(Hex(Id(widget)), Hex(sync)));
	CheckShowRecord(name, widget, excluded);
	CheckWindow(name, widget, excluded);
}

void OpenReader(const std::shared_ptr<State> &state, const QString &file) {
	state->before = VisibleWindows();
	const auto path = state->dir + file;
	const auto opened = Core::App().iv().showMarkdown(path);
	Check(opened, u"the reader accepted %1"_q.arg(file), path);
	state->reader = LargestNewWindow(state->before);
	state->readerSync = Affinity(state->reader.data());
}

[[nodiscard]] bool ReaderShown(const std::shared_ptr<State> &state) {
	if (state->reader.isNull()) {
		state->reader = LargestNewWindow(state->before);
	}
	return !state->reader.isNull() && state->reader->isVisible();
}

[[nodiscard]] bool ReaderClosed(const std::shared_ptr<State> &state) {
	return state->reader.isNull() || !state->reader->isVisible();
}

void OpenPanel(const std::shared_ptr<State> &state) {
	state->panel = std::make_unique<Ui::SeparatePanel>();
	state->panel->setTitle(rpl::single(u"Streamer mode test"_q));
	state->panel->setInnerSize(QSize(360, 240));
	state->panel->showInner(
		base::make_unique_q<Ui::RpWidget>(state->panel.get()));
	state->panelSync = Affinity(state->panel.get());
}

void OpenPlain(const std::shared_ptr<State> &state) {
	state->plain = std::make_unique<QWidget>();
	state->plain->setWindowTitle(u"Streamer mode plain window"_q);
	state->plain->resize(320, 200);
	state->plain->show();
	state->plainSync = Affinity(state->plain.get());
}

void AddHold(
		not_null<Runner*> runner,
		const std::shared_ptr<State> &state,
		const QString &label,
		Fn<QString()> skip) {
	runner->add({
		.name = u"hold for the outside probe: %1"_q.arg(label),
		.skipReason = [=] {
			const auto reason = skip();
			return !reason.isEmpty()
				? reason
				: state->probe
				? QString()
				: u"no outside probe"_q;
		},
		.run = [=] {
			LogRaw(u"HOLD %1 main=%2 reader=%3 panel=%4 plain=%5"_q.arg(
				label,
				Hex(Id(state->mainWindow.data())),
				Hex(Id(state->reader.data())),
				Hex(Id(state->panel.get())),
				Hex(Id(state->plain.get()))));
		},
		.until = [=] {
			return QFile::exists(state->dir + label + u".ack"_q);
		},
		.timeout = kHoldTimeout,
	});
}

} // namespace

void SetupScenario(not_null<Runner*> runner) {
	const auto state = std::make_shared<State>();
	const auto fresh = [=] {
		return state->startedOn
			? u"streamer mode was on at launch"_q
			: QString();
	};
	const auto startedOn = [=] {
		return state->startedOn
			? QString()
			: u"streamer mode was off at launch"_q;
	};

	runner->waitEvent(u"launch_finished"_q);
	runner->add({
		.name = u"read the launch state"_q,
		.then = [=] {
			QCoreApplication::instance()->installNativeEventFilter(
				&Watcher());

			auto dir = qEnvironmentVariable("AYU_STREAMER_TEST_DIR");
			if (!dir.isEmpty()
				&& !dir.endsWith(QChar('/'))
				&& !dir.endsWith(QChar('\\'))) {
				dir += QChar('/');
			}
			state->dir = dir;
			state->probe = (qEnvironmentVariable("AYU_STREAMER_TEST_PROBE")
				== u"1"_q);
			Check(
				!dir.isEmpty() && QDir(dir).exists(),
				u"the test folder exists"_q,
				dir);
			Check(
				QFile::exists(dir + u"sample1.md"_q),
				u"the sample file exists"_q,
				dir + u"sample1.md"_q);

			const auto window = Core::App().activePrimaryWindow();
			state->mainWindow = window ? window->widget().get() : nullptr;
			state->startedOn = AyuSettings::getInstance().streamerMode();
			Note(u"streamer mode at launch: %1"_q.arg(
				state->startedOn ? u"on"_q : u"off"_q));
			Check(!state->mainWindow.isNull(), u"the main window exists"_q);
			CheckWindow(
				u"main window at launch"_q,
				state->mainWindow.data(),
				state->startedOn);
		},
	});

	// Launch with streamer mode off.
	runner->add({
		.name = u"open a reader, streamer mode off"_q,
		.skipReason = fresh,
		.run = [=] { OpenReader(state, u"sample1.md"_q); },
		.until = [=] { return ReaderShown(state); },
		.then = [=] {
			CheckOpened(
				u"reader opened with streamer mode off"_q,
				state->reader.data(),
				state->readerSync,
				false);
		},
	});
	AddHold(runner, state, u"a1"_q, fresh);
	runner->add({
		.name = u"turn streamer mode on"_q,
		.skipReason = fresh,
		.run = [=] { AyuSettings::getInstance().setStreamerMode(true); },
		.then = [=] {
			CheckWindow(
				u"main window after turning on"_q,
				state->mainWindow.data(),
				true);
			CheckWindow(
				u"open reader after turning on"_q,
				state->reader.data(),
				true);
		},
	});
	AddHold(runner, state, u"a2"_q, fresh);
	runner->add({
		.name = u"close the reader"_q,
		.skipReason = fresh,
		.run = [=] { Core::App().iv().closeAll(); },
		.until = [=] { return ReaderClosed(state); },
	});
	runner->add({
		.name = u"open a reader, streamer mode on"_q,
		.skipReason = fresh,
		.run = [=] { OpenReader(state, u"sample2.md"_q); },
		.until = [=] { return ReaderShown(state); },
		.then = [=] {
			CheckOpened(
				u"reader opened with streamer mode on"_q,
				state->reader.data(),
				state->readerSync,
				true);
		},
	});
	AddHold(runner, state, u"a4"_q, fresh);
	runner->add({
		.name = u"open a panel and a plain window, streamer mode on"_q,
		.skipReason = fresh,
		.run = [=] {
			OpenPanel(state);
			OpenPlain(state);
		},
		.until = [=] {
			return state->panel->isVisible() && state->plain->isVisible();
		},
		.then = [=] {
			CheckOpened(
				u"panel opened with streamer mode on"_q,
				state->panel.get(),
				state->panelSync,
				true);
			CheckOpened(
				u"plain window opened with streamer mode on"_q,
				state->plain.get(),
				state->plainSync,
				true);
		},
	});
	AddHold(runner, state, u"a5"_q, fresh);
	runner->add({
		.name = u"recreate the native window of the plain window"_q,
		.skipReason = fresh,
		.run = [=] {
			state->plainOldId = Id(state->plain.get());
			state->holder = std::make_unique<QWidget>();
			state->plain->setParent(state->holder.get());
			state->plain->setParent(nullptr);
			state->plain->show();
			state->plainSync = Affinity(state->plain.get());
		},
		.until = [=] { return state->plain->isVisible(); },
		.then = [=] {
			const auto id = Id(state->plain.get());
			Check(
				id && (id != state->plainOldId),
				u"the plain window has a new native window"_q,
				u"old=%1 new=%2"_q.arg(Hex(state->plainOldId), Hex(id)));
			CheckOpened(
				u"recreated plain window, streamer mode on"_q,
				state->plain.get(),
				state->plainSync,
				true);
		},
	});
	AddHold(runner, state, u"a6"_q, fresh);
	runner->add({
		.name = u"turn streamer mode off"_q,
		.skipReason = fresh,
		.run = [=] { AyuSettings::getInstance().setStreamerMode(false); },
		.then = [=] {
			CheckWindow(
				u"main window after turning off"_q,
				state->mainWindow.data(),
				false);
			CheckWindow(
				u"reader after turning off"_q,
				state->reader.data(),
				false);
			CheckWindow(
				u"panel after turning off"_q,
				state->panel.get(),
				false);
			CheckWindow(
				u"plain window after turning off"_q,
				state->plain.get(),
				false);
		},
	});
	AddHold(runner, state, u"a7"_q, fresh);
	runner->add({
		.name = u"open one more reader, streamer mode off again"_q,
		.skipReason = fresh,
		.run = [=] { OpenReader(state, u"sample3.md"_q); },
		.until = [=] { return ReaderShown(state); },
		.then = [=] {
			CheckOpened(
				u"reader opened after turning off"_q,
				state->reader.data(),
				state->readerSync,
				false);
		},
	});
	runner->add({
		.name = u"leave streamer mode on for the next launch"_q,
		.skipReason = fresh,
		.run = [=] { AyuSettings::getInstance().setStreamerMode(true); },
		.then = [=] {
			CheckWindow(
				u"main window, on for the next launch"_q,
				state->mainWindow.data(),
				true);
			CheckWindow(
				u"reader, on for the next launch"_q,
				state->reader.data(),
				true);
		},
	});

	// Launch with streamer mode on, as saved by the launch above.
	runner->add({
		.name = u"open a reader, streamer mode on since launch"_q,
		.skipReason = startedOn,
		.run = [=] { OpenReader(state, u"sample1.md"_q); },
		.until = [=] { return ReaderShown(state); },
		.then = [=] {
			CheckOpened(
				u"reader opened, streamer mode on since launch"_q,
				state->reader.data(),
				state->readerSync,
				true);
		},
	});
	AddHold(runner, state, u"b1"_q, startedOn);
	runner->add({
		.name = u"open a panel, streamer mode on since launch"_q,
		.skipReason = startedOn,
		.run = [=] { OpenPanel(state); },
		.until = [=] { return state->panel->isVisible(); },
		.then = [=] {
			CheckOpened(
				u"panel opened, streamer mode on since launch"_q,
				state->panel.get(),
				state->panelSync,
				true);
		},
	});
	AddHold(runner, state, u"b2"_q, startedOn);
	runner->add({
		.name = u"turn streamer mode off after a launch with it on"_q,
		.skipReason = startedOn,
		.run = [=] { AyuSettings::getInstance().setStreamerMode(false); },
		.then = [=] {
			CheckWindow(
				u"main window, off after a launch with it on"_q,
				state->mainWindow.data(),
				false);
			CheckWindow(
				u"reader, off after a launch with it on"_q,
				state->reader.data(),
				false);
			CheckWindow(
				u"panel, off after a launch with it on"_q,
				state->panel.get(),
				false);
		},
	});
	AddHold(runner, state, u"b3"_q, startedOn);

	runner->add({
		.name = u"close the test windows"_q,
		.run = [=] {
			state->panel = nullptr;
			state->plain = nullptr;
			state->holder = nullptr;
			Core::App().iv().closeAll();
		},
		.until = [=] { return ReaderClosed(state); },
	});
}

} // namespace Test

#endif // _DEBUG
