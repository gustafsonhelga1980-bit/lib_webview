// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/webview_embed.h"

#include "webview/webview_data_stream.h"
#include "webview/webview_dialog.h"
#include "webview/webview_interface.h"
#include "base/algorithm.h"
#include "base/debug_log.h"
#include "base/event_filter.h"
#include "base/never_freed_pointer.h"
#include "base/options.h"
#include "base/invoke_queued.h"
#include "base/platform/base_platform_info.h"
#include "base/integration.h"

#include <QtWidgets/QWidget>
#include <QtGui/QWindow>
#include <QtCore/QCoreApplication>
#include <QtCore/QJsonDocument>
#include <QtCore/QTimer>

#include <charconv>
#include <chrono>
#include <tuple>
#include <vector>

namespace Webview {
namespace {

struct WindowsState {
	std::vector<Window*> windows;
	std::vector<std::unique_ptr<Interface>> failedShutdowns;
	std::vector<Fn<void(bool)>> closeDone;
	std::vector<Fn<void()>> ownerCloseHandlers;
	std::optional<std::chrono::steady_clock::time_point> closeDeadline;
	uint64 generation = 0;
	int creating = 0;
	bool closing = false;
	bool runningClose = false;
	bool waitingForPopup = false;
	bool resumeScheduled = false;
	bool retryScheduled = false;
	bool terminalFailure = false;
};

constexpr auto kShutdownRetryInterval = 50;
constexpr auto kShutdownTimeout = std::chrono::seconds(10);

[[nodiscard]] WindowsState &State() {
	static auto result = base::NeverFreedPointer<WindowsState>();
	result.createIfNull();
	return *result;
}

[[nodiscard]] bool NavigationSchemeAllowed(const std::string &uri) {
	const auto lower = QString::fromStdString(uri).toLower();
	return lower.startsWith(u"http://"_q)
		|| lower.startsWith(u"https://"_q)
		|| lower.startsWith(u"tonsite://"_q)
		|| lower.startsWith(u"ton://"_q);
}

[[nodiscard]] bool ExternalNavigationSchemeAllowed(const std::string &uri) {
	const auto lower = QString::fromStdString(uri).toLower();
	return NavigationSchemeAllowed(uri) || lower.startsWith(u"mailto:"_q);
}

[[nodiscard]] bool ShutdownBackend(std::unique_ptr<Interface> backend) {
	if (!backend) {
		return true;
	}
	backend->detachCallbacks();
	if (backend->shutdown()) {
		return true;
	}
	State().failedShutdowns.push_back(std::move(backend));
	return false;
}

[[nodiscard]] bool RetryFailedShutdowns() {
	auto &state = State();
	auto failed = base::take(state.failedShutdowns);
	for (auto &backend : failed) {
		[[maybe_unused]] const auto stopped
			= ShutdownBackend(std::move(backend));
	}
	return state.failedShutdowns.empty();
}

void ContinueCloseAll();

[[nodiscard]] bool ScheduleCloseRetry() {
	auto &state = State();
	if (state.retryScheduled) {
		return true;
	}
	const auto context = QCoreApplication::instance();
	if (!context) {
		return false;
	}
	state.retryScheduled = true;
	QTimer::singleShot(kShutdownRetryInterval, context, [] {
		auto &state = State();
		state.retryScheduled = false;
		ContinueCloseAll();
	});
	return true;
}

void ScheduleContinueCloseAll() {
	auto &state = State();
	if (state.resumeScheduled) {
		return;
	}
	state.resumeScheduled = true;
	const auto resume = [] {
		auto &state = State();
		state.resumeScheduled = false;
		ContinueCloseAll();
	};
	if (const auto context = QCoreApplication::instance()) {
		InvokeQueued(context, resume);
	} else {
		resume();
	}
}

void ContinueCloseAll() {
	auto &state = State();
	if (!state.closing || state.runningClose) {
		return;
	}
	if (!state.closeDeadline && !state.terminalFailure) {
		state.closeDeadline = std::chrono::steady_clock::now()
			+ kShutdownTimeout;
	}
	if (InsideBlockingPopup()) {
		if (!state.waitingForPopup) {
			state.waitingForPopup = true;
			CloseBlockingPopup();
			RunWhenBlockingPopupFinished([] {
				auto &state = State();
				state.waitingForPopup = false;
				ContinueCloseAll();
			});
		}
		return;
	}

	state.runningClose = true;
	CloseBlockingPopup();
	auto success = RetryFailedShutdowns();
	const auto windows = state.windows;
	for (const auto window : windows) {
		if (base::contains(state.windows, window)) {
			success = window->close() && success;
		}
	}
	auto ownerCloseHandlers = base::take(state.ownerCloseHandlers);
	for (auto &handler : ownerCloseHandlers) {
		if (handler) {
			handler();
		}
	}
	if (state.creating) {
		state.runningClose = false;
		return;
	}
	success = state.failedShutdowns.empty() && success;
	if (!success) {
		const auto retry = state.closeDeadline
			&& (std::chrono::steady_clock::now() < *state.closeDeadline)
			&& ScheduleCloseRetry();
		state.runningClose = false;
		if (retry) {
			return;
		}
		state.closeDeadline.reset();
		state.terminalFailure = true;
	} else {
		state.closeDeadline.reset();
		state.terminalFailure = false;
		state.closing = false;
		state.runningClose = false;
	}
	auto callbacks = base::take(state.closeDone);
	for (auto &callback : callbacks) {
		if (callback) {
			callback(success);
		}
	}
}

base::options::toggle OptionWebviewDebugEnabled({
	.id = kOptionWebviewDebugEnabled,
	.name = "Enable webview inspecting",
	.description = "Right click and choose Inspect in the webview windows. (on macOS launch Safari, open from Develop menu)",
});

base::options::toggle OptionWebviewLegacyEdge({
	.id = kOptionWebviewLegacyEdge,
	.name = "Force legacy Edge WebView",
	.description = "Skip modern CoreWebView2 check and force using legacy Edge WebView on Windows.",
	.scope = base::options::windows,
	.restartRequired = true,
});

} // namespace

const char kOptionWebviewDebugEnabled[] = "webview-debug-enabled";

const char kOptionWebviewLegacyEdge[] = "webview-legacy-edge";

Window::Window(QWidget *parent, WindowConfig config) {
	State().windows.push_back(this);
	_registered = true;
	if (createWebView(parent, config)) {
		setDialogHandler(nullptr);
	}
}

Window::~Window() {
	unregisterWindow();
	auto webview = std::move(_webview);
	auto closeHandler = base::take(_closeHandler);
	disableCallbacks();
	if (webview) {
		webview->detachCallbacks();
	}
	closeHandler = nullptr;
	auto &state = State();
	if (!ShutdownBackend(std::move(webview)) && !state.closing) {
		state.closing = true;
		++state.generation;
		ScheduleContinueCloseAll();
	}
}

bool Window::createWebView(QWidget *parent, const WindowConfig &config) {
	Expects(!_webview);

	auto &state = State();
	if (state.closing) {
		return false;
	}
	const auto generation = state.generation;
	++state.creating;
	auto webview = CreateInstance({
		.parent = parent,
		.opaqueBg = config.opaqueBg,
		.messageHandler = messageHandler(),
		.navigationStartHandler = navigationStartHandler(),
		.navigationDoneHandler = navigationDoneHandler(),
		.externalNavigationHandler = externalNavigationHandler(),
		.externalWindowCloseHandler = externalWindowCloseHandler(),
		.dialogHandler = dialogHandler(),
		.asyncDialogHandler = asyncDialogHandler(),
		.dataRequestHandler = dataRequestHandler(),
		.dataProtocolOverride = config.dataProtocolOverride.toStdString(),
		.userDataPath = config.storageId.path.toStdString(),
		.userDataToken = config.storageId.token.toStdString(),
		.debug = OptionWebviewDebugEnabled.value(),
		.safe = config.safe,
		.allowThirdPartyCookies = config.allowThirdPartyCookies,
		.mode = config.mode,
		.windowStyle = config.windowStyle,
		.windowMargins = config.windowMargins,
		.initialSize = config.initialSize,
		.shellMessageToken = config.shellMessageToken.toStdString(),
		.network = config.network,
	});
	const auto ready = webview && webview->creationSucceeded();
	if (!ready || state.closing || state.generation != generation) {
		const auto stopped = ShutdownBackend(std::move(webview));
		if (!stopped && !state.closing) {
			state.closing = true;
			++state.generation;
		}
	} else {
		_webview = std::move(webview);
	}
	--state.creating;
	if (!state.creating && state.closing) {
		ScheduleContinueCloseAll();
	}
	return (_webview != nullptr);
}

bool Window::close() {
	unregisterWindow();
	auto webview = std::move(_webview);
	auto handler = base::take(_closeHandler);
	disableCallbacks();
	if (webview) {
		webview->detachCallbacks();
	}
	if (handler) {
		State().ownerCloseHandlers.push_back(std::move(handler));
	}
	return ShutdownBackend(std::move(webview));
}

void Window::unregisterWindow() {
	if (!base::take(_registered)) {
		return;
	}
	auto &windows = State().windows;
	const auto i = std::find(windows.begin(), windows.end(), this);
	if (i != end(windows)) {
		windows.erase(i);
	}
}

void Window::disableCallbacks() {
	*_callbacksEnabled = false;
	[[maybe_unused]] auto callbacks = std::tuple(
		base::take(_messageHandler),
		base::take(_navigationStartHandler),
		base::take(_navigationDoneHandler),
		base::take(_externalNavigationHandler),
		base::take(_externalWindowCloseHandler),
		base::take(_dialogHandler),
		base::take(_asyncDialogHandler),
		base::take(_dataRequestHandler),
		base::take(_interactionHandler));
	_lifetime.destroy();
}

void CloseAll(Fn<void(bool)> done) {
	auto &state = State();
	if (done) {
		state.closeDone.push_back(std::move(done));
	}
	if (state.runningClose || state.waitingForPopup) {
		CloseBlockingPopup();
		return;
	}
	if (!state.closing || state.terminalFailure) {
		state.closing = true;
		state.terminalFailure = false;
		state.closeDeadline = std::chrono::steady_clock::now()
			+ kShutdownTimeout;
		++state.generation;
	}
	ContinueCloseAll();
}

QWidget *Window::widget() const {
	return _webview ? _webview->widget() : nullptr;
}

void *Window::winId() const {
	return _webview ? _webview->winId() : nullptr;
}

PopupAnchor Window::popupAnchor() const {
	return _webview ? _webview->popupAnchor() : PopupAnchor();
}

void Window::updateTheme(
		QColor opaqueBg,
		QColor scrollBg,
		QColor scrollBgOver,
		QColor scrollBarBg,
		QColor scrollBarBgOver) {
	if (!_webview) {
		return;
	}
#ifndef Q_OS_MAC
	const auto wrap = [](QColor color) {
		return u"rgba(%1, %2, %3, %4)"_q
			.arg(color.red())
			.arg(color.green())
			.arg(color.blue())
			.arg(color.alphaF()).toStdString();
	};
	const auto function = R"(
function() {
	const style = document.createElement('style');
	style.textContent = ' \
::-webkit-scrollbar { \
	border-radius: 5px !important; \
	border: 3px solid transparent !important; \
	background-color: )" + wrap(scrollBg) + R"( !important; \
	background-clip: content-box !important; \
	width: 10px !important; \
} \
::-webkit-scrollbar:hover { \
	background-color: )" + wrap(scrollBgOver) + R"( !important; \
} \
::-webkit-scrollbar-thumb { \
	border-radius: 5px !important; \
	border: 3px solid transparent !important; \
	background-color: )" + wrap(scrollBarBg) + R"( !important; \
	background-clip: content-box !important; \
} \
::-webkit-scrollbar-thumb:hover { \
	background-color: )" + wrap(scrollBarBgOver) + R"( !important; \
} \
';
  document.head.append(style);
}
)";
	_webview->init(
		"document.addEventListener('DOMContentLoaded', "
		+ function
		+ ", false);");
	_webview->eval("(" + function + "());");
#endif
	_webview->setOpaqueBg(opaqueBg);
}

void Window::navigate(const QString &url) {
	if (_webview) {
		_webview->navigate(url.toStdString());
	}
}

void Window::navigateToData(const QString &id) {
	if (_webview) {
		_webview->navigateToData(id.toStdString());
	}
}

void Window::loadHtml(const QString &html, const QString &baseUrl) {
	if (_webview) {
		_webview->loadHtml(html.toStdString(), baseUrl.toStdString());
	}
}

void Window::reload() {
	if (_webview) {
		_webview->reload();
	}
}

void Window::init(const QByteArray &js) {
	if (_webview) {
		_webview->init(js.toStdString());
	}
}

void Window::eval(const QByteArray &js) {
	if (_webview) {
		_webview->eval(js.toStdString());
	}
}

void Window::focus() {
	if (_webview) {
		_webview->focus();
	}
}

void Window::resize(QSize size) {
	if (_webview) {
		_webview->resize(size.width(), size.height());
	}
}

void Window::setFullscreen(bool fullscreen) {
	if (_webview) {
		_webview->setFullscreen(fullscreen);
	}
}

void Window::setInteractionHandler(Fn<void()> handler) {
	_interactionHandler = std::move(handler);
	if (_webview) {
		const auto window = this;
		const auto enabled = _callbacksEnabled;
		_webview->setInteractionHandler([window, enabled] {
			if (!*enabled) {
				return;
			}
			base::Integration::Instance().enterFromEventLoop([&] {
				if (!*enabled) {
					return;
				}
				const auto callback = window->_interactionHandler;
				if (callback) {
					callback();
				}
			});
		});
	}
}

void Window::refreshNavigationHistoryState() {
	if (_webview) {
		_webview->refreshNavigationHistoryState();
	}
}

auto Window::navigationHistoryState() const
-> rpl::producer<NavigationHistoryState>{
	if (!_webview) {
		return rpl::never<NavigationHistoryState>();
	}

	return [data = _webview->navigationHistoryState()](
			auto consumer) mutable {
		auto result = rpl::lifetime();

		std::move(
			data
		) | rpl::on_next([=](NavigationHistoryState state) {
			base::Integration::Instance().enterFromEventLoop([&] {
				consumer.put_next_copy(state);
			});
		}, result);

		return result;
	};
}

ZoomController *Window::zoomController() const {
	return _webview ? _webview->zoomController() : nullptr;
}

void Window::setMessageHandler(Fn<void(Message)> handler) {
	_messageHandler = std::move(handler);
}

void Window::setMessageHandler(Fn<void(std::string)> handler) {
	if (!handler) {
		setMessageHandler(Fn<void(Message)>());
		return;
	}
	setMessageHandler([=](Message message) {
		handler(std::move(message.text));
	});
}

void Window::setMessageHandler(Fn<void(const QJsonDocument&)> handler) {
	if (!handler) {
		setMessageHandler(Fn<void(Message)>());
		return;
	}
	setMessageHandler([=](Message message) {
		auto error = QJsonParseError();
		auto document = QJsonDocument::fromJson(
			QByteArray::fromRawData(message.text.data(), message.text.size()),
			&error);
		if (error.error == QJsonParseError::NoError) {
			handler(std::move(document));
		}
	});
}

Fn<void(Message)> Window::messageHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](Message message) {
		if (!*enabled) {
			return;
		}
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				return;
			}
			const auto callback = window->_messageHandler;
			if (callback) {
				callback(std::move(message));
			}
		});
	};
}

void Window::setNavigationStartHandler(Fn<bool(QString,bool)> handler) {
	if (!handler) {
		_navigationStartHandler = nullptr;
		return;
	}
	_navigationStartHandler = [=](std::string uri, bool newWindow) {
		return handler(QString::fromStdString(uri), newWindow);
	};
}

void Window::setNavigationDoneHandler(Fn<void(bool)> handler) {
	_navigationDoneHandler = std::move(handler);
}

void Window::setExternalNavigationHandler(Fn<void(QString)> handler) {
	if (!handler) {
		_externalNavigationHandler = nullptr;
		return;
	}
	_externalNavigationHandler = [=](std::string uri) {
		handler(QString::fromStdString(uri));
	};
}

void Window::setExternalWindowCloseHandler(Fn<void()> handler) {
	_externalWindowCloseHandler = std::move(handler);
}

void Window::setCloseHandler(Fn<void()> handler) {
	_closeHandler = std::move(handler);
}

void Window::setDialogHandler(Fn<DialogResult(DialogArgs)> handler) {
	_dialogHandler = handler ? handler : DefaultDialogHandler;
}

void Window::setAsyncDialogHandler(AsyncDialogHandler handler) {
	_asyncDialogHandler = std::move(handler);
}

void Window::setDataRequestHandler(Fn<DataResult(DataRequest)> handler) {
	_dataRequestHandler = std::move(handler);
}

Fn<bool(std::string,bool)> Window::navigationStartHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](std::string message, bool newWindow) {
		if (!NavigationSchemeAllowed(message) || !*enabled) {
			return false;
		}
		auto result = true;
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				result = false;
				return;
			}
			const auto callback = window->_navigationStartHandler;
			if (callback) {
				result = callback(
					std::move(message),
					newWindow);
			}
		});
		return result;
	};
}

Fn<void(std::string)> Window::externalNavigationHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](std::string uri) {
		if (!ExternalNavigationSchemeAllowed(uri) || !*enabled) {
			return;
		}
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				return;
			}
			const auto callback = window->_externalNavigationHandler;
			if (callback) {
				callback(std::move(uri));
			}
		});
	};
}

Fn<void(bool)> Window::navigationDoneHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](bool success) {
		if (!*enabled) {
			return;
		}
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				return;
			}
			const auto callback = window->_navigationDoneHandler;
			if (callback) {
				callback(success);
			}
		});
	};
}

Fn<void()> Window::externalWindowCloseHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled] {
		if (!*enabled) {
			return;
		}
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				return;
			}
			const auto callback = window->_externalWindowCloseHandler;
			if (callback) {
				callback();
			}
		});
	};
}

Fn<DialogResult(DialogArgs)> Window::dialogHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](DialogArgs args) {
		auto result = DialogResult();
		if (!*enabled) {
			return result;
		}
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				return;
			}
			const auto callback = window->_dialogHandler;
			if (callback) {
				args.parent = window->widget();
				result = callback(std::move(args));
			}
		});
		return result;
	};
}

AsyncDialogHandler Window::asyncDialogHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](
			DialogArgs args,
			std::function<void(DialogResult)> done) {
		if (!*enabled) {
			return false;
		}
		auto result = false;
		base::Integration::Instance().enterFromEventLoop([&] {
			if (!*enabled) {
				return;
			}
			const auto callback = window->_asyncDialogHandler;
			if (callback) {
				args.parent = window->widget();
				result = callback(std::move(args), std::move(done));
			}
		});
		return result;
	};
}

Fn<DataResult(DataRequest)> Window::dataRequestHandler() const {
	const auto window = this;
	const auto enabled = _callbacksEnabled;
	return [window, enabled](DataRequest request) {
		if (!*enabled) {
			return DataResult::Failed;
		}
		const auto callback = window->_dataRequestHandler;
		return callback
			? callback(std::move(request))
			: DataResult::Failed;
	};
}

void ParseRangeHeaderFor(DataRequest &request, std::string_view header) {
	const auto unsupported = [&] {
		LOG(("Unsupported range header: ")
			+ QString::fromUtf8(header.data(), header.size()));
	};
	if (header.compare(0, 6, "bytes=")) {
		return unsupported();
	}
	const auto range = std::string_view(header).substr(6);
	const auto separator = range.find('-');
	if (separator == range.npos) {
		return unsupported();
	}
	const auto startFrom = range.data();
	const auto startTill = startFrom + separator;
	const auto finishFrom = startTill + 1;
	const auto finishTill = startFrom + range.size();
	if (finishTill > finishFrom) {
		const auto done = std::from_chars(
			finishFrom,
			finishTill,
			request.limit);
		if (done.ec != std::errc() || done.ptr != finishTill) {
			request.limit = 0;
			return unsupported();
		}
		request.limit += 1; // 0-499 means first 500 bytes.
	} else {
		request.limit = -1;
	}
	if (startTill > startFrom) {
		const auto done = std::from_chars(
			startFrom,
			startTill,
			request.offset);
		if (done.ec != std::errc() || done.ptr != startTill) {
			request.offset = request.limit = 0;
			return unsupported();
		} else if (request.limit > 0) {
			request.limit -= request.offset;
			if (request.limit <= 0) {
				request.offset = request.limit = 0;
				return unsupported();
			}
		}
	}
}

} // namespace Webview
