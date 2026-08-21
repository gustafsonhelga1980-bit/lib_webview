// This file is part of Desktop App Toolkit,
// a set of libraries for developing nice desktop applications.
//
// For license and copyright information please follow this link:
// https://github.com/desktop-app/legal/blob/master/LEGAL
//
#include "webview/platform/win/webview_windows_edge_chromium.h"

#include "webview/webview_data_stream.h"
#include "webview/webview_embed.h"
#include "webview/platform/win/webview_windows_data_stream.h"
#include "base/algorithm.h"
#include "base/basic_types.h"
#include "base/event_filter.h"
#include "base/flat_map.h"
#include "base/invoke_queued.h"
#include "base/options.h"
#include "base/variant.h"
#include "base/unique_qptr.h"
#include "base/weak_ptr.h"
#include "base/platform/base_platform_info.h"
#include "base/platform/win/base_windows_co_task_mem.h"
#include "base/platform/win/base_windows_winrt.h"
#include "base/platform/win/wrl/wrl_implements_h.h"

#include <wrl/event.h>

#include <QtCore/QCoreApplication>
#include <QtCore/QUrl>
#include <QtGui/QDesktopServices>
#include <QtGui/QWindow>
#include <QtWidgets/QWidget>

#include <crl/common/crl_common_on_main_guarded.h>
#include <rpl/variable.h>

#include <string>
#include <locale>
#include <memory>
#include <shellapi.h>
#include <shlwapi.h>
#include <WebView2.h>
#include <WebView2EnvironmentOptions.h>

namespace Webview::EdgeChromium {
namespace {

constexpr auto kDataUrlPrefix
	= std::string_view("http://desktop-app-resource/");
constexpr auto kRouteProbeUrl
	= std::string_view("http://telegram-vless-route-check.invalid/");

[[nodiscard]] std::wstring ToWide(std::string_view string) {
	const auto length = MultiByteToWideChar(
		CP_UTF8,
		0,
		string.data(),
		string.size(),
		nullptr,
		0);
	auto result = std::wstring(length, wchar_t{});
	MultiByteToWideChar(
		CP_UTF8,
		0,
		string.data(),
		string.size(),
		result.data(),
		result.size());
	return result;
}

[[nodiscard]] std::string FromWide(std::wstring_view string) {
	const auto length = WideCharToMultiByte(
		CP_UTF8,
		0,
		string.data(),
		string.size(),
		nullptr,
		0,
		nullptr,
		nullptr);
	auto result = std::string(length, char{});
	WideCharToMultiByte(
		CP_UTF8,
		0,
		string.data(),
		string.size(),
		result.data(),
		result.size(),
		nullptr,
		nullptr);
	return result;
}

[[nodiscard]] std::string FromWide(const base::CoTaskMemString &string) {
	return string ? FromWide(string.data()) : std::string();
}

[[nodiscard]] bool IsManagedUrl(std::string_view value) {
	const auto parsed = QUrl(
		QString::fromUtf8(value.data(), value.size()),
		QUrl::StrictMode);
	if (!parsed.isValid()) {
		return false;
	}
	const auto scheme = parsed.scheme();
	if (scheme.compare(QStringLiteral("http"), Qt::CaseInsensitive) == 0
		|| scheme.compare(QStringLiteral("https"), Qt::CaseInsensitive) == 0) {
		return true;
	}
	if (scheme.compare(QStringLiteral("about"), Qt::CaseInsensitive) == 0
		&& parsed.toString(QUrl::FullyEncoded) == QStringLiteral("about:blank")) {
		return true;
	}
	return false;
}

[[nodiscard]] bool ValidManagedProxy(const HttpProxy &proxy) {
	const auto validCredentials = [](const std::string &value) {
		return !value.empty()
			&& value.size() <= 255
			&& value.find('\0') == std::string::npos;
	};
	return proxy.host == "127.0.0.1"
		&& proxy.port
		&& validCredentials(proxy.username)
		&& validCredentials(proxy.password);
}

[[nodiscard]] bool StartsWithInsensitive(
		std::wstring_view value,
		std::wstring_view prefix) {
	return value.size() >= prefix.size()
		&& CompareStringOrdinal(
			value.data(),
			int(prefix.size()),
			prefix.data(),
			int(prefix.size()),
			TRUE) == CSTR_EQUAL;
}

[[nodiscard]] bool HasWebView2EnvironmentOverride() {
	constexpr auto kPrefix = std::wstring_view(L"WEBVIEW2_");
	const auto block = GetEnvironmentStringsW();
	if (!block) {
		return true;
	}
	const auto guard = gsl::finally([&] { FreeEnvironmentStringsW(block); });
	for (auto current = block; *current;) {
		const auto entry = std::wstring_view(current);
		const auto separator = entry.find(L'=');
		if (separator != std::wstring_view::npos
			&& StartsWithInsensitive(entry.substr(0, separator), kPrefix)) {
			return true;
		}
		current += entry.size() + 1;
	}
	return false;
}

[[nodiscard]] bool HasEdgeWebViewSwitchOverride() {
	constexpr auto kSwitch = std::wstring_view(L"--edge-webview-switches");
	auto count = int();
	const auto arguments = CommandLineToArgvW(GetCommandLineW(), &count);
	if (!arguments) {
		return true;
	}
	const auto guard = gsl::finally([&] { LocalFree(arguments); });
	for (auto i = 0; i != count; ++i) {
		const auto argument = std::wstring_view(arguments[i]);
		if (StartsWithInsensitive(argument, kSwitch)
			&& (argument.size() == kSwitch.size()
				|| argument[kSwitch.size()] == L'=')) {
			return true;
		}
	}
	return false;
}

[[nodiscard]] bool RegistryKeyContainsWebView2Overrides(
		HKEY root,
		const wchar_t *path,
		REGSAM view) {
	auto key = HKEY();
	const auto opened = RegOpenKeyExW(
		root,
		path,
		0,
		KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS | view,
		&key);
	if (opened == ERROR_FILE_NOT_FOUND
		|| opened == ERROR_PATH_NOT_FOUND
		|| opened == ERROR_INVALID_PARAMETER) {
		return false;
	} else if (opened != ERROR_SUCCESS) {
		return true;
	}
	const auto guard = gsl::finally([&] { RegCloseKey(key); });
	auto subkeyCount = DWORD();
	auto valueCount = DWORD();
	const auto queried = RegQueryInfoKeyW(
		key,
		nullptr,
		nullptr,
		nullptr,
		&subkeyCount,
		nullptr,
		nullptr,
		&valueCount,
		nullptr,
		nullptr,
		nullptr,
		nullptr);
	return queried != ERROR_SUCCESS || subkeyCount != 0 || valueCount != 0;
}

[[nodiscard]] bool HasWebView2PolicyOverride() {
	constexpr auto kCurrent
		= L"Software\\Policies\\Microsoft\\Edge\\WebView2";
	constexpr auto kLegacy
		= L"Software\\Policies\\Microsoft\\EmbeddedBrowserWebView"
			L"\\LoaderOverride";
	const auto check = [](HKEY root, const wchar_t *path) {
		return RegistryKeyContainsWebView2Overrides(
				root,
				path,
				KEY_WOW64_64KEY)
			|| RegistryKeyContainsWebView2Overrides(
				root,
				path,
				KEY_WOW64_32KEY);
	};
	return check(HKEY_LOCAL_MACHINE, kCurrent)
		|| check(HKEY_CURRENT_USER, kCurrent)
		|| check(HKEY_LOCAL_MACHINE, kLegacy)
		|| check(HKEY_CURRENT_USER, kLegacy);
}

[[nodiscard]] bool HasManagedStartupOverride() {
	// WebView2 processes environment variables, policy and this application
	// switch after the options object. Any of them could replace or append a
	// proxy switch, so managed mode rejects the process instead of attempting
	// to out-order an attacker-controlled override.
	return HasWebView2EnvironmentOverride()
		|| HasEdgeWebViewSwitchOverride()
		|| HasWebView2PolicyOverride();
}

[[nodiscard]] bool IsProxyUri(
		std::string_view value,
		std::uint16_t port) {
	const auto expected = std::string("http://127.0.0.1:")
		+ std::to_string(port);
	return value == expected || value == (expected + '/');
}

[[nodiscard]] bool IsBasicChallenge(std::wstring_view value) {
	const auto challenge = QString::fromWCharArray(
		value.data(),
		value.size()).trimmed();
	constexpr auto kPrefixSize = 5;
	return challenge.size() >= kPrefixSize
		&& challenge.left(kPrefixSize).compare(
			QStringLiteral("Basic"),
			Qt::CaseInsensitive) == 0
		&& (challenge.size() == kPrefixSize
			|| challenge.at(kPrefixSize).isSpace());
}

[[nodiscard]] std::wstring ManagedBrowserArguments(std::uint16_t port) {
	// Credentials are deliberately supplied only through the authentication
	// event. Keep them out of both the process command line and diagnostics.
	// Chromium otherwise has implicit localhost and DNS/UDP escape paths.
	return L"--disable-features=ElasticOverscroll"
		L" --proxy-server=http://127.0.0.1:" + std::to_wstring(port)
		+ L" --proxy-bypass-list=<-loopback>"
		+ L" --disable-quic"
		+ L" --force-webrtc-ip-handling-policy=disable_non_proxied_udp"
		+ L" --webrtc-ip-handling-policy=disable_non_proxied_udp"
		+ L" --host-resolver-rules=\"MAP * ~NOTFOUND, EXCLUDE 127.0.0.1\"";
}

class Handler
	: public winrt::implements<
		Handler,
		ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler,
		ICoreWebView2CreateCoreWebView2ControllerCompletedHandler,
		ICoreWebView2WebMessageReceivedEventHandler,
		ICoreWebView2PermissionRequestedEventHandler,
		ICoreWebView2NavigationStartingEventHandler,
		ICoreWebView2NavigationCompletedEventHandler,
		ICoreWebView2ContentLoadingEventHandler,
		ICoreWebView2DocumentTitleChangedEventHandler,
		ICoreWebView2SourceChangedEventHandler,
		ICoreWebView2NewWindowRequestedEventHandler,
		ICoreWebView2ScriptDialogOpeningEventHandler,
		ICoreWebView2WebResourceRequestedEventHandler,
		ICoreWebView2BasicAuthenticationRequestedEventHandler,
		ICoreWebView2DownloadStartingEventHandler,
		ICoreWebView2LaunchingExternalUriSchemeEventHandler,
		ICoreWebView2ProcessFailedEventHandler,
		ICoreWebView2BrowserProcessExitedEventHandler,
		ICoreWebView2ZoomFactorChangedEventHandler>
	, public ZoomController
	, public base::has_weak_ptr {

public:
	Handler(
		Config config,
		HWND handle,
		std::function<void(not_null<Handler*>)> saveThis,
		std::function<void()> readyHandler,
		std::function<void()> failureHandler);
	~Handler();

	const winrt::com_ptr<ICoreWebView2Environment> &environment() const {
		return _environment;
	}
	const winrt::com_ptr<ICoreWebView2Controller> &controller() const {
		return _controller;
	}
	const winrt::com_ptr<ICoreWebView2> &webview() const {
		return _webview;
	}
	[[nodiscard]] bool valid() const {
		return _window && _environment && _controller && _webview;
	}

	void environmentCreationFailed();
	void beginShutdown(bool ownerRequested = false);
	[[nodiscard]] bool shutdownComplete() const;
	void releaseRuntime();

	void setOpaqueBg(QColor opaqueBg);

	HRESULT STDMETHODCALLTYPE Invoke(
		HRESULT res,
		ICoreWebView2Environment *env) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		HRESULT res,
		ICoreWebView2Controller *controller) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2WebMessageReceivedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2PermissionRequestedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2NavigationStartingEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2NavigationCompletedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2ContentLoadingEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		IUnknown *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2SourceChangedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2NewWindowRequestedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2ScriptDialogOpeningEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2WebResourceRequestedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2BasicAuthenticationRequestedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2DownloadStartingEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2LaunchingExternalUriSchemeEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2ProcessFailedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2Environment *sender,
		ICoreWebView2BrowserProcessExitedEventArgs *args) override;
	HRESULT STDMETHODCALLTYPE Invoke(
		ICoreWebView2Controller *sender,
		IUnknown *args) override;

	rpl::producer<int> zoomValue() override {
		return _zoomValue.value();
	}
	void setZoom(int zoom) {
		if (_controller) {
			_controller->put_ZoomFactor(zoom / 100.);
		}
	}

	rpl::producer<NavigationHistoryState> navigationHistoryState() {
		return _navigationHistoryState.value();
	}

	[[nodiscard]] ZoomController *zoomController() {
		return this;
	}

private:
	[[nodiscard]] HRESULT fail();
	[[nodiscard]] bool setupSucceeded(HRESULT result);
	void notifyReady();
	void scheduleShutdownRetry();
	void completePendingRequests();
	void wipeProxyCredentials();
	void updateHistoryStates();

	HWND _window = nullptr;
	winrt::com_ptr<ICoreWebView2Environment> _environment;
	winrt::com_ptr<ICoreWebView2Environment5> _environment5;
	winrt::com_ptr<ICoreWebView2Controller> _controller;
	winrt::com_ptr<ICoreWebView2> _webview;
	std::function<void(Webview::Message)> _messageHandler;
	std::function<bool(std::string, bool)> _navigationStartHandler;
	std::function<void(bool)> _navigationDoneHandler;
	std::function<void(std::string)> _externalNavigationHandler;
	std::function<DialogResult(DialogArgs)> _dialogHandler;
	std::function<DataResult(DataRequest)> _dataRequestHandler;
	std::function<void()> _readyHandler;
	std::function<void()> _failureHandler;
	std::function<void()> _externalWindowCloseHandler;
	base::flat_map<
		winrt::com_ptr<ICoreWebView2WebResourceRequestedEventArgs>,
		winrt::com_ptr<ICoreWebView2Deferral>> _pending;

	rpl::variable<NavigationHistoryState> _navigationHistoryState;
	rpl::variable<int> _zoomValue;

	QColor _opaqueBg;
	std::wstring _proxyUsername;
	std::wstring _proxyPassword;
	std::string _notifiedExternalUri;
	std::uint16_t _proxyPort = 0;
	UINT64 _routeProbeNavigationId = 0;
	UINT64 _notifiedExternalNavigationId = 0;
	UINT32 _browserProcessId = 0;
	EventRegistrationToken _browserProcessExitedToken = {};
	bool _debug = false;
	bool _managed = false;
	bool _proxyAuthenticationAttempted = false;
	bool _routeProbePending = false;
	bool _routeProven = false;
	bool _environmentCompletionPending = true;
	bool _controllerCompletionPending = false;
	bool _environmentMayOwnBrowser = false;
	bool _browserProcessExitSubscribed = false;
	bool _browserProcessExited = false;
	bool _shutdownStarted = false;
	bool _ownerShutdownRequested = false;
	bool _runtimeReleased = false;
	bool _failed = false;
	bool _failureNotificationActive = false;
	bool _destroying = false;

};

Handler::Handler(
	Config config,
	HWND handle,
	std::function<void(not_null<Handler*>)> saveThis,
	std::function<void()> readyHandler,
	std::function<void()> failureHandler)
: _window(handle)
, _messageHandler(std::move(config.messageHandler))
, _navigationStartHandler(std::move(config.navigationStartHandler))
, _navigationDoneHandler(std::move(config.navigationDoneHandler))
, _externalNavigationHandler(
	std::move(config.externalNavigationHandler))
, _dialogHandler(std::move(config.dialogHandler))
, _dataRequestHandler(std::move(config.dataRequestHandler))
, _readyHandler(std::move(readyHandler))
, _failureHandler(std::move(failureHandler))
, _externalWindowCloseHandler(
	std::move(config.externalWindowCloseHandler))
, _opaqueBg(config.opaqueBg)
, _proxyUsername(ToWide(config.network.proxy.username))
, _proxyPassword(ToWide(config.network.proxy.password))
, _proxyPort(config.network.proxy.port)
, _debug(config.debug)
, _managed(config.network.mode == NetworkMode::HttpProxy) {
	saveThis(this);
	setOpaqueBg(_opaqueBg);
}

Handler::~Handler() {
	wipeProxyCredentials();
}

void Handler::wipeProxyCredentials() {
	if (!_proxyUsername.empty()) {
		SecureZeroMemory(
			_proxyUsername.data(),
			_proxyUsername.size() * sizeof(wchar_t));
		_proxyUsername.clear();
	}
	if (!_proxyPassword.empty()) {
		SecureZeroMemory(
			_proxyPassword.data(),
			_proxyPassword.size() * sizeof(wchar_t));
		_proxyPassword.clear();
	}
}

HRESULT Handler::fail() {
	if (_failed || _destroying) {
		return E_FAIL;
	}
	_failed = true;
	_failureNotificationActive = true;
	const auto failed = base::take(_failureHandler);
	const auto notifyOwner = base::take(_externalWindowCloseHandler);
	beginShutdown();

	const auto weak = base::make_weak(this);
	if (failed) {
		failed();
	}
	if (weak && notifyOwner) {
		notifyOwner();
	}
	if (weak) {
		_failureNotificationActive = false;
		scheduleShutdownRetry();
	}
	return E_FAIL;
}

bool Handler::setupSucceeded(HRESULT result) {
	if (result == S_OK || !_managed) {
		return true;
	}
	(void)fail();
	return false;
}

void Handler::environmentCreationFailed() {
	_environmentCompletionPending = false;
	if (_shutdownStarted) {
		scheduleShutdownRetry();
	}
}

void Handler::completePendingRequests() {
	auto pending = base::take(_pending);
	for (auto &entry : pending) {
		if (entry.second) {
			entry.second->Complete();
		}
	}
}

void Handler::beginShutdown(bool ownerRequested) {
	_ownerShutdownRequested |= ownerRequested;
	if (_shutdownStarted) {
		return;
	}
	_shutdownStarted = true;
	_destroying = true;
	_window = nullptr;
	_readyHandler = nullptr;
	_failureHandler = nullptr;
	_externalWindowCloseHandler = nullptr;
	_messageHandler = nullptr;
	_navigationStartHandler = nullptr;
	_navigationDoneHandler = nullptr;
	_externalNavigationHandler = nullptr;
	_notifiedExternalUri.clear();
	_notifiedExternalNavigationId = 0;
	_dialogHandler = nullptr;
	_dataRequestHandler = nullptr;
	wipeProxyCredentials();
	completePendingRequests();
	if (_controller) {
		_controller->Close();
	}
	_webview = nullptr;
	_controller = nullptr;
}

bool Handler::shutdownComplete() const {
	return _runtimeReleased
		|| (_shutdownStarted
			&& !_failureNotificationActive
			&& !_environmentCompletionPending
			&& !_controllerCompletionPending
			&& (!_environmentMayOwnBrowser || _browserProcessExited));
}

void Handler::releaseRuntime() {
	Expects(shutdownComplete());
	completePendingRequests();
	_webview = nullptr;
	_controller = nullptr;
	if (_browserProcessExitSubscribed && _environment5) {
		_environment5->remove_BrowserProcessExited(
			_browserProcessExitedToken);
	}
	_browserProcessExitSubscribed = false;
	_environment5 = nullptr;
	_environment = nullptr;
	_runtimeReleased = true;
}

void Handler::notifyReady() {
	const auto callback = base::take(_readyHandler);
	if (callback) {
		callback();
	}
}

void Handler::scheduleShutdownRetry() {
	if (!_ownerShutdownRequested) {
		return;
	} else if (const auto context = QCoreApplication::instance()) {
		InvokeQueued(context, [] { Webview::CloseAll(); });
	}
}

void Handler::setOpaqueBg(QColor opaqueBg) {
	_opaqueBg = Platform::IsWindows10OrGreater()
		? QColor(255, 255, 255, 0)
		: opaqueBg;
	if (const auto late = _controller.try_as<ICoreWebView2Controller2>()) {
		late->put_DefaultBackgroundColor({
			uchar(_opaqueBg.alpha()),
			uchar(_opaqueBg.red()),
			uchar(_opaqueBg.green()),
			uchar(_opaqueBg.blue())
		});
	}
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		HRESULT res,
		ICoreWebView2Environment *env) {
	_environmentCompletionPending = false;
	if (res != S_OK || !env) {
		if (_shutdownStarted) {
			scheduleShutdownRetry();
			return S_OK;
		}
		return fail();
	}
	_environment.copy_from(env);
	if (!_environment) {
		return fail();
	}
	_environmentMayOwnBrowser = true;
	_environment5 = _environment.try_as<ICoreWebView2Environment5>();
	if (!_environment5
		|| _environment5->add_BrowserProcessExited(
			this,
			&_browserProcessExitedToken) != S_OK) {
		return fail();
	}
	_browserProcessExitSubscribed = true;
	if (_shutdownStarted) {
		scheduleShutdownRetry();
		return S_OK;
	}
	_controllerCompletionPending = true;
	const auto result = _environment->CreateCoreWebView2Controller(
		_window,
		this);
	if (result != S_OK) {
		_controllerCompletionPending = false;
		return fail();
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		HRESULT res,
		ICoreWebView2Controller *controller) {
	_controllerCompletionPending = false;
	if (_shutdownStarted) {
		if (res == S_OK && controller) {
			auto closing = winrt::com_ptr<ICoreWebView2Controller>();
			closing.copy_from(controller);
			if (closing) {
				closing->Close();
			}
		}
		scheduleShutdownRetry();
		return S_OK;
	}
	if (res != S_OK || !controller) {
		_window = nullptr;
		return fail();
	}
	_controller.copy_from(controller);
	if (!_controller) {
		return fail();
	}

	auto hr = _controller->get_CoreWebView2(_webview.put());
	if (hr != S_OK || !_webview) {
		return fail();
	}
	if (_webview->get_BrowserProcessId(&_browserProcessId) != S_OK
		|| !_browserProcessId) {
		return fail();
	}
	auto token = ::EventRegistrationToken();
	if (!setupSucceeded(_webview->add_WebMessageReceived(this, &token))
		|| !setupSucceeded(_webview->add_PermissionRequested(this, &token))
		|| !setupSucceeded(_webview->add_NavigationStarting(this, &token))
		|| !setupSucceeded(_webview->add_NavigationCompleted(this, &token))
		|| !setupSucceeded(_webview->add_ContentLoading(this, &token))
		|| !setupSucceeded(_webview->add_DocumentTitleChanged(this, &token))
		|| !setupSucceeded(_webview->add_SourceChanged(this, &token))
		|| !setupSucceeded(_webview->add_NewWindowRequested(this, &token))
		|| !setupSucceeded(_webview->add_ScriptDialogOpening(this, &token))
		|| !setupSucceeded(_webview->add_WebResourceRequested(this, &token))
		|| !setupSucceeded(_controller->add_ZoomFactorChanged(this, &token))) {
		return E_FAIL;
	}
	if (_managed) {
		const auto webview4 = _webview.try_as<ICoreWebView2_4>();
		const auto webview10 = _webview.try_as<ICoreWebView2_10>();
		const auto webview18 = _webview.try_as<ICoreWebView2_18>();
		if (!webview4 || !webview10 || !webview18) {
			return fail();
		}
		if (!setupSucceeded(_webview->add_ProcessFailed(this, &token))
			|| !setupSucceeded(webview4->add_DownloadStarting(this, &token))
			|| !setupSucceeded(webview10->add_BasicAuthenticationRequested(
				this,
				&token))
			|| !setupSucceeded(webview18->add_LaunchingExternalUriScheme(
				this,
				&token))) {
			return E_FAIL;
		}
	}

	const auto filter = ToWide(kDataUrlPrefix) + L'*';
	hr = _webview->AddWebResourceRequestedFilter(
		filter.c_str(),
		COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
	if (!setupSucceeded(hr)) {
		return E_FAIL;
	}

	auto settings = winrt::com_ptr<ICoreWebView2Settings>();
	hr = _webview->get_Settings(settings.put());
	if (hr != S_OK || !settings) {
		return _managed ? fail() : E_FAIL;
	}
	if (!setupSucceeded(settings->put_AreDefaultContextMenusEnabled(_debug))
		|| !setupSucceeded(settings->put_AreDevToolsEnabled(_debug))
		|| !setupSucceeded(settings->put_AreDefaultScriptDialogsEnabled(FALSE))
		|| !setupSucceeded(settings->put_IsStatusBarEnabled(FALSE))) {
		return E_FAIL;
	}
	if (_managed) {
		const auto settings3 = settings.try_as<ICoreWebView2Settings3>();
		if (!settings3) {
			return fail();
		} else if (!setupSucceeded(
			settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE))) {
			return E_FAIL;
		}
	}

	setOpaqueBg(_opaqueBg);
	if (_managed) {
		_routeProbePending = true;
		const auto probe = ToWide(kRouteProbeUrl);
		if (_webview->Navigate(probe.c_str()) != S_OK) {
			return fail();
		}
	} else {
		notifyReady();
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2WebMessageReceivedEventArgs *args) {
	auto sourceUrl = base::CoTaskMemString();
	args->get_Source(sourceUrl.put());
	auto mainUrl = base::CoTaskMemString();
	sender->get_Source(mainUrl.put());
	if (!sourceUrl
		|| !mainUrl
		|| std::wstring_view(sourceUrl.data()) != mainUrl.data()) {
		return S_OK;
	}

	auto message = base::CoTaskMemString();
	const auto result = args->TryGetWebMessageAsString(message.put());

	if (result == S_OK && message) {
		const auto messageText = FromWide(message);
		const auto sourceText = FromWide(sourceUrl);
		const auto weak = base::make_weak(this);
		_messageHandler(Webview::Message{
			.text = messageText,
			.sourceUrl = sourceText,
		});
		if (!weak || _destroying) {
			// The handler destroyed the webview, so `sender` and the rest
			// of the object graph below this callback are already gone.
			return S_OK;
		}
		sender->PostWebMessageAsString(message.data());
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2PermissionRequestedEventArgs *args) {
	auto kind = COREWEBVIEW2_PERMISSION_KIND{};
	const auto result = args->get_PermissionKind(&kind);
	if (result == S_OK) {
		if (kind == COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ) {
			// Never let the page read the clipboard on its own, not even
			// after asking the user: navigator.clipboard.read/readText()
			// would give any embedded content silent access to whatever
			// the user copied. The embedder is expected to expose its own
			// method for that, gated on a real user interaction.
			args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
		}
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2NavigationStartingEventArgs *args) {
	if (!args) {
		return _managed ? fail() : E_INVALIDARG;
	}
	auto uri = base::CoTaskMemString();
	const auto result = args->get_Uri(uri.put());
	if (_managed && (result != S_OK || !uri)) {
		return fail();
	}
	const auto url = FromWide(uri);
	if (_managed
		&& _routeProbePending
		&& std::string_view(url) == kRouteProbeUrl) {
		if (args->get_NavigationId(&_routeProbeNavigationId) != S_OK
			|| !_routeProbeNavigationId) {
			return fail();
		}
		return S_OK;
	} else if (_managed && !_routeProven) {
		if (url == "about:blank") {
			return S_OK;
		}
		args->put_Cancel(TRUE);
		return fail();
	} else if (_managed && !IsManagedUrl(url)) {
		if (args->put_Cancel(TRUE) != S_OK) {
			return fail();
		}
		auto isUserInitiated = BOOL(FALSE);
		if (args->get_IsUserInitiated(&isUserInitiated) != S_OK) {
			return fail();
		}
		const auto callback = isUserInitiated
			? _externalNavigationHandler
			: nullptr;
		if (callback) {
			if (args->get_NavigationId(
					&_notifiedExternalNavigationId) != S_OK
				|| !_notifiedExternalNavigationId) {
				return fail();
			}
			_notifiedExternalUri = url;
			callback(url);
		}
		return S_OK;
	}

	if (result == S_OK && uri && _navigationStartHandler) {
		const auto weak = base::make_weak(this);
		const auto allowed = _navigationStartHandler(url, false);
		if (!weak || _destroying) {
			return S_OK;
		} else if (!allowed) {
			const auto cancelled = args->put_Cancel(TRUE);
			if (_managed && cancelled != S_OK) {
				return fail();
			}
			return S_OK;
		}
	}
	updateHistoryStates();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2NavigationCompletedEventArgs *args) {
	if (!args) {
		return _managed ? fail() : E_INVALIDARG;
	}
	if (_managed && _routeProbePending) {
		auto navigationId = UINT64();
		if (args->get_NavigationId(&navigationId) != S_OK) {
			return fail();
		} else if (navigationId != _routeProbeNavigationId) {
			return S_OK;
		} else if (!_proxyAuthenticationAttempted) {
			return fail();
		}
		_routeProbePending = false;
		_routeProven = true;
		const auto weak = base::make_weak(this);
		notifyReady();
		if (!weak || _destroying) {
			return S_OK;
		}
		return S_OK;
	}
	if (_notifiedExternalNavigationId) {
		auto navigationId = UINT64();
		if (args->get_NavigationId(&navigationId) != S_OK) {
			return fail();
		} else if (navigationId == _notifiedExternalNavigationId) {
			_notifiedExternalUri.clear();
			_notifiedExternalNavigationId = 0;
		}
	}
	auto isSuccess = BOOL(FALSE);
	const auto result = args->get_IsSuccess(&isSuccess);

	if (_navigationDoneHandler) {
		const auto weak = base::make_weak(this);
		_navigationDoneHandler(result == S_OK && isSuccess);
		if (!weak || _destroying) {
			return S_OK;
		}
	}
	updateHistoryStates();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2ContentLoadingEventArgs *args) {
	updateHistoryStates();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		IUnknown *args) {
	updateHistoryStates();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2SourceChangedEventArgs *args) {
	updateHistoryStates();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2NewWindowRequestedEventArgs *args) {
	if (!args) {
		return _managed ? fail() : E_INVALIDARG;
	}
	const auto handled = args->put_Handled(TRUE);
	if (_managed) {
		if (handled != S_OK) {
			return fail();
		}
		auto isUserInitiated = BOOL(FALSE);
		if (args->get_IsUserInitiated(&isUserInitiated) != S_OK) {
			return fail();
		} else if (!isUserInitiated) {
			return S_OK;
		}
		auto uri = base::CoTaskMemString();
		if (args->get_Uri(uri.put()) != S_OK || !uri) {
			return fail();
		}
		const auto callback = _externalNavigationHandler;
		if (callback) {
			callback(FromWide(uri));
		}
		return S_OK;
	}
	auto uri = base::CoTaskMemString();
	const auto result = args->get_Uri(uri.put());
	auto isUserInitiated = BOOL{};
	args->get_IsUserInitiated(&isUserInitiated);

	if (result == S_OK && uri && isUserInitiated) {
		const auto url = FromWide(uri);
		if (_navigationStartHandler && _navigationStartHandler(url, true)) {
			QDesktopServices::openUrl(QString::fromStdString(url));
		}
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2BasicAuthenticationRequestedEventArgs *args) {
	if (!_managed || !args) {
		return _managed ? fail() : S_OK;
	}
	if (args->put_Cancel(TRUE) != S_OK) {
		return fail();
	}

	auto uri = base::CoTaskMemString();
	auto challenge = base::CoTaskMemString();
	if (args->get_Uri(uri.put()) != S_OK
		|| !uri
		|| args->get_Challenge(challenge.put()) != S_OK
		|| !challenge
		|| !IsProxyUri(FromWide(uri), _proxyPort)
		|| !IsBasicChallenge(challenge.data())) {
		return _routeProbePending ? fail() : S_OK;
	} else if (_proxyAuthenticationAttempted) {
		// Repeating credentials after a rejection cannot recover this fixed
		// sidecar endpoint and risks answering a different challenge.
		return fail();
	}

	_proxyAuthenticationAttempted = true;
	auto response = winrt::com_ptr<ICoreWebView2BasicAuthenticationResponse>();
	if (args->get_Response(response.put()) != S_OK
		|| !response
		|| response->put_UserName(_proxyUsername.c_str()) != S_OK
		|| response->put_Password(_proxyPassword.c_str()) != S_OK
		|| args->put_Cancel(FALSE) != S_OK) {
		return fail();
	}
	wipeProxyCredentials();
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2DownloadStartingEventArgs *args) {
	if (!_managed || !args) {
		return _managed ? fail() : S_OK;
	}
	if (args->put_Cancel(TRUE) != S_OK
		|| args->put_Handled(TRUE) != S_OK) {
		return fail();
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2LaunchingExternalUriSchemeEventArgs *args) {
	if (!_managed || !args) {
		return _managed ? fail() : S_OK;
	}
	if (args->put_Cancel(TRUE) != S_OK) {
		return fail();
	}
	auto isUserInitiated = BOOL(FALSE);
	if (args->get_IsUserInitiated(&isUserInitiated) != S_OK) {
		return fail();
	} else if (!isUserInitiated) {
		return S_OK;
	}
	auto uri = base::CoTaskMemString();
	if (args->get_Uri(uri.put()) != S_OK || !uri) {
		return fail();
	}
	const auto url = FromWide(uri);
	if (_notifiedExternalUri == url) {
		_notifiedExternalUri.clear();
		_notifiedExternalNavigationId = 0;
		return S_OK;
	}
	_notifiedExternalUri.clear();
	_notifiedExternalNavigationId = 0;
	const auto callback = _externalNavigationHandler;
	if (callback) {
		callback(url);
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2ProcessFailedEventArgs *args) {
	return _managed ? fail() : S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2Environment *sender,
		ICoreWebView2BrowserProcessExitedEventArgs *args) {
	auto processId = UINT32();
	if (!args
		|| args->get_BrowserProcessId(&processId) != S_OK
		|| !processId
		|| (_browserProcessId && processId != _browserProcessId)) {
		return fail();
	}
	_browserProcessId = processId;
	_browserProcessExited = true;
	scheduleShutdownRetry();
	return _shutdownStarted ? S_OK : fail();
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2ScriptDialogOpeningEventArgs *args) {
	auto kind = COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT;
	auto hr = args->get_Kind(&kind);
	if (hr != S_OK) {
		return S_OK;
	}

	auto uri = base::CoTaskMemString();
	auto text = base::CoTaskMemString();
	auto value = base::CoTaskMemString();
	hr = args->get_Uri(uri.put());
	if (hr != S_OK || !uri) {
		return S_OK;
	}
	hr = args->get_Message(text.put());
	if (hr != S_OK || !text) {
		return S_OK;
	}
	hr = args->get_DefaultText(value.put());
	if (hr != S_OK || !value) {
		return S_OK;
	}

	const auto type = [&] {
		switch (kind) {
		case COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT:
			return DialogType::Alert;
		case COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM:
			return DialogType::Confirm;
		case COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT:
			return DialogType::Prompt;
		}
		return DialogType::Alert;
	}();
	// The handler may spin a nested event loop, and anything running in it
	// may destroy the webview together with this handler.
	const auto weak = base::make_weak(this);
	const auto result = _dialogHandler(DialogArgs{
		.type = type,
		.value = FromWide(value),
		.text = FromWide(text),
		.url = FromWide(uri),
	});
	if (!weak || _destroying) {
		return S_OK;
	}

	if (result.accepted) {
		args->Accept();
		if (kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT) {
			const auto wide = ToWide(result.text);
			args->put_ResultText(wide.c_str());
		}
	}
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2Controller *sender,
		IUnknown *args) {
	auto zoom = float64(0);
	sender->get_ZoomFactor(&zoom);
	_zoomValue = zoom * 100;
	return S_OK;
}

HRESULT STDMETHODCALLTYPE Handler::Invoke(
		ICoreWebView2 *sender,
		ICoreWebView2WebResourceRequestedEventArgs *args) {
	auto request = winrt::com_ptr<ICoreWebView2WebResourceRequest>();
	auto hr = args->get_Request(request.put());
	if (hr != S_OK || !request) {
		return S_OK;
	}
	auto uri = base::CoTaskMemString();
	hr = request->get_Uri(uri.put());
	if (hr != S_OK || !uri) {
		return S_OK;
	}
	auto headers = winrt::com_ptr<ICoreWebView2HttpRequestHeaders>();
	hr = request->get_Headers(headers.put());
	if (hr != S_OK || !headers) {
		return S_OK;
	}
	winrt::com_ptr<ICoreWebView2HttpHeadersCollectionIterator> iterator;
	hr = headers->GetIterator(iterator.put());
	if (hr != S_OK || !iterator) {
		return S_OK;
	}
	const auto ansi = FromWide(uri);
	const auto prefix = kDataUrlPrefix.size();
	if (ansi.size() <= prefix || ansi.compare(0, prefix, kDataUrlPrefix)) {
		return S_OK;
	}

	constexpr auto fail = [](
			ICoreWebView2Environment *environment,
			ICoreWebView2WebResourceRequestedEventArgs *args) {
		auto response = winrt::com_ptr<ICoreWebView2WebResourceResponse>();
		auto hr = environment->CreateWebResourceResponse(
			nullptr,
			404,
			L"Not Found",
			L"",
			response.put());
		if (hr == S_OK && response) {
			args->put_Response(response.get());
		}
		return S_OK;
	};
	constexpr auto done = [](
			ICoreWebView2Environment *environment,
			ICoreWebView2WebResourceRequestedEventArgs *args,
			DataResponse resolved) {
		auto &stream = resolved.stream;
		if (!stream) {
			return fail(environment, args);
		}
		const auto length = stream->size();
		const auto offset = resolved.streamOffset;
		const auto total = resolved.totalSize ? resolved.totalSize : length;
		const auto partial = (offset > 0) || (total != length);
		auto headers = L""
			L"Content-Type: " + ToWide(stream->mime()) +
			L"\nAccess-Control-Allow-Origin: *"
			L"\nAccept-Ranges: bytes"
			L"\nCache-Control: no-store"
			L"\nContent-Length: " + std::to_wstring(length);
		if (partial) {
			headers += L"\nContent-Range: bytes "
				+ std::to_wstring(offset)
				+ L'-'
				+ std::to_wstring(offset + length - 1)
				+ L'/'
				+ std::to_wstring(total);
		}
		auto response = winrt::com_ptr<ICoreWebView2WebResourceResponse>();
		auto hr = environment->CreateWebResourceResponse(
			Microsoft::WRL::Make<DataStreamCOM>(std::move(stream)).Detach(),
			partial ? 206 : 200,
			partial ? L"Partial Content" : L"OK",
			headers.c_str(),
			response.put());
		if (hr == S_OK && response) {
			args->put_Response(response.get());
		}
		return S_OK;
	};
	const auto callbackCompleted = std::make_shared<bool>(false);
	const auto callback = crl::guard(this, [=](DataResponse response) {
		if (_destroying || !_environment) {
			return;
		}
		*callbackCompleted = true;
		const auto weak = base::make_weak(this);
		done(_environment.get(), args, std::move(response));
		if (!weak || _destroying) {
			return;
		}
		auto copy = winrt::com_ptr<ICoreWebView2WebResourceRequestedEventArgs>();
		copy.copy_from(args);
		if (const auto deferral = _pending.take(copy)) {
			(*deferral)->Complete();
		}
	});
	auto prepared = DataRequest{
		.id = ansi.substr(prefix),
		.done = std::move(callback),
	};
	while (true) {
		auto hasCurrent = BOOL();
		hr = iterator->get_HasCurrentHeader(&hasCurrent);
		if (hr != S_OK || !hasCurrent) {
			break;
		}
		auto name = base::CoTaskMemString();
		auto value = base::CoTaskMemString();
		hr = iterator->GetCurrentHeader(name.put(), value.put());
		if (hr != S_OK || !name || !value) {
			break;
		} else if (FromWide(name) == "Range") {
			const auto data = FromWide(value);
			ParseRangeHeaderFor(prepared, FromWide(value));
		}
		auto hasNext = BOOL();
		hr = iterator->MoveNext(&hasNext);
		if (hr != S_OK || !hasNext) {
			break;
		}
	}

	const auto weak = base::make_weak(this);
	const auto result = _dataRequestHandler
		? _dataRequestHandler(prepared)
		: DataResult::Failed;
	if (!weak || _destroying) {
		return S_OK;
	}
	if (result == DataResult::Failed) {
		return fail(_environment.get(), args);
	} else if (result == DataResult::Pending) {
		auto deferral = winrt::com_ptr<ICoreWebView2Deferral>();
		hr = args->GetDeferral(deferral.put());
		if (hr != S_OK || !deferral) {
			return fail(_environment.get(), args);
		}
		if (*callbackCompleted) {
			deferral->Complete();
			return S_OK;
		}
		auto copy = winrt::com_ptr<ICoreWebView2WebResourceRequestedEventArgs>();
		copy.copy_from(args);
		_pending.emplace(std::move(copy), std::move(deferral));
	}
	return S_OK;
}

void Handler::updateHistoryStates() {
	if (!_webview || (_managed && !_routeProven)) {
		return;
	};
	auto canGoBack = BOOL(FALSE);
	auto canGoForward = BOOL(FALSE);
	auto url = base::CoTaskMemString();
	auto title = base::CoTaskMemString();
	_webview->get_CanGoBack(&canGoBack);
	_webview->get_CanGoForward(&canGoForward);
	_webview->get_Source(url.put());
	_webview->get_DocumentTitle(title.put());
	_navigationHistoryState = NavigationHistoryState{
		.url = FromWide(url),
		.title = FromWide(title),
		.canGoBack = (canGoBack == TRUE),
		.canGoForward = (canGoForward == TRUE),
	};
}

class Instance final : public Interface, public base::has_weak_ptr {
public:
	explicit Instance(Config &&config);
	~Instance();

	[[nodiscard]] bool failed() const;
	[[nodiscard]] bool shutdown() override;

	void navigate(std::string url) override;
	void navigateToData(std::string id) override;
	void reload() override;

	void init(std::string js) override;
	void eval(std::string js) override;

	void focus() override;
	void setInteractionHandler(Fn<void()> handler) override;

	QWidget *widget() override;

	void refreshNavigationHistoryState() override;
	auto navigationHistoryState()
	-> rpl::producer<NavigationHistoryState> override;

	void setOpaqueBg(QColor opaqueBg) override;

	[[nodiscard]] ZoomController *zoomController() override;

private:
	struct NavigateToUrl {
		std::string url;
	};
	struct NavigateToData {
		std::string id;
	};
	struct InitScript {
		std::string script;
	};
	struct EvalScript {
		std::string script;
	};

	using ReadyStep = std::variant<
		NavigateToUrl,
		NavigateToData,
		InitScript,
		EvalScript>;

	void start(Config &&config);
	[[nodiscard]] bool ready() const;
	void closeFailed();
	void detachWindow();
	void processReadySteps();
	void resizeToWindow();

	base::unique_qptr<QWindow> _window;
	HWND _handle = nullptr;
	winrt::com_ptr<IUnknown> _ownedHandler;
	Handler *_handler = nullptr;
	std::vector<ReadyStep> _waitingForReady;
	base::unique_qptr<QWidget> _widget;
	bool _pendingFocus = false;
	bool _readyFlag = false;
	bool _failedFlag = false;
	bool _shutdownFinished = false;
	bool _comInitialized = false;
	Fn<void()> _interactionHandler;
	WNDPROC _originalWndProc = nullptr;

};

Instance::Instance(Config &&config)
: _window(MakeFramelessWindow())
, _handle(HWND(_window->winId()))
, _widget(
	QWidget::createWindowContainer(
		_window,
		config.parent,
		Qt::FramelessWindowHint)) {
	_widget->show();
	const auto initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	_comInitialized = SUCCEEDED(initialized);
	if (!_comInitialized
		&& config.network.mode == NetworkMode::HttpProxy) {
		closeFailed();
		return;
	}

	init("if(window===window.top){window.external={invoke:s=>window.chrome.webview.postMessage(s)}}");
	start(std::move(config));
}

Instance::~Instance() {
	const auto stopped = shutdown();
	Ensures(stopped);
	Ensures(!_handler && !_ownedHandler);
	if (_comInitialized) {
		CoUninitialize();
	}
}

void Instance::detachWindow() {
	if (_originalWndProc && _handle) {
		SetWindowLongPtrW(
			_handle,
			GWLP_WNDPROC,
			reinterpret_cast<LONG_PTR>(_originalWndProc));
		RemovePropW(_handle, L"WebviewOrigProc");
		RemovePropW(_handle, L"WebviewInstance");
		_originalWndProc = nullptr;
	}
	_widget = nullptr;
	_handle = nullptr;
	_window = nullptr;
}

void Instance::start(Config &&config) {
	auto options = winrt::com_ptr<ICoreWebView2EnvironmentOptions>(
		Microsoft::WRL::Make<CoreWebView2EnvironmentOptions>().Detach(),
		winrt::take_ownership_from_abi);
	const auto managed = (config.network.mode == NetworkMode::HttpProxy);
	const auto arguments = managed
		? ManagedBrowserArguments(config.network.proxy.port)
		: std::wstring(L"--disable-features=ElasticOverscroll");
	if (!options
		|| options->put_AdditionalBrowserArguments(arguments.c_str()) != S_OK) {
		closeFailed();
		return;
	}

	auto handler = (Handler*)nullptr;
	const auto ready = [=] {
		_readyFlag = true;
		if (_handler && !_failedFlag) {
			processReadySteps();
		}
	};
	const auto failed = [=] {
		closeFailed();
	};
	const auto wpath = ToWide(config.userDataPath);
	auto owned = winrt::make<Handler>(
		std::move(config),
		_handle,
		[&](not_null<Handler*> that) { handler = that; },
		crl::guard(this, ready),
		crl::guard(this, failed));
	const auto result = CreateCoreWebView2EnvironmentWithOptions(
		nullptr,
		wpath.empty() ? nullptr : wpath.c_str(),
		options.get(),
		handler);
	if (result == S_OK) {
		_ownedHandler = std::move(owned);
		_handler = handler;
		if (_readyFlag && !_failedFlag) {
			processReadySteps();
		}
	} else {
		handler->environmentCreationFailed();
		closeFailed();
	}
}

bool Instance::failed() const {
	return _failedFlag || !_handler;
}

bool Instance::shutdown() {
	if (_shutdownFinished) {
		return true;
	}
	if (!_handler) {
		detachWindow();
		_ownedHandler = nullptr;
		_shutdownFinished = true;
		return true;
	}
	_handler->beginShutdown(true);
	detachWindow();
	if (!_handler->shutdownComplete()) {
		return false;
	}
	_handler->releaseRuntime();
	_handler = nullptr;
	_ownedHandler = nullptr;
	_shutdownFinished = true;
	return true;
}

void Instance::closeFailed() {
	_failedFlag = true;
	_waitingForReady.clear();
	if (_handler) {
		_handler->beginShutdown();
	}
	detachWindow();
}

void Instance::processReadySteps() {
	if (_failedFlag || !_handler || !_handler->valid()) {
		closeFailed();
		return;
	}
	Expects(ready());

	const auto guard = base::make_weak(this);
	if (guard) {
		_handler->controller()->put_IsVisible(TRUE);
	}
	if (const auto widget = guard ? _widget.get() : nullptr) {
		base::install_event_filter(widget, [=](not_null<QEvent*> e) {
			if (e->type() == QEvent::Resize || e->type() == QEvent::Move) {
				InvokeQueued(widget, [=] { resizeToWindow(); });
			}
			return base::EventFilterResult::Continue;
		});
		resizeToWindow();
	}
	if (guard && _interactionHandler) {
		const auto weak = base::make_weak(this);
		_originalWndProc = reinterpret_cast<WNDPROC>(
			SetWindowLongPtrW(
				_handle,
				GWLP_WNDPROC,
				reinterpret_cast<LONG_PTR>(+[](
						HWND hwnd,
						UINT msg,
						WPARAM wParam,
						LPARAM lParam) -> LRESULT {
					if (msg == WM_PARENTNOTIFY) {
						const auto event = LOWORD(wParam);
						if (event == WM_LBUTTONDOWN
							|| event == WM_RBUTTONDOWN
							|| event == WM_MBUTTONDOWN) {
							const auto instance = reinterpret_cast<Instance*>(
								GetPropW(hwnd, L"WebviewInstance"));
							if (instance && instance->_interactionHandler) {
								instance->_interactionHandler();
							}
						}
					}
					const auto original = reinterpret_cast<WNDPROC>(
						GetPropW(hwnd, L"WebviewOrigProc"));
					return original
						? CallWindowProcW(original, hwnd, msg, wParam, lParam)
						: DefWindowProcW(hwnd, msg, wParam, lParam);
				})));
		SetPropW(
			_handle,
			L"WebviewOrigProc",
			reinterpret_cast<HANDLE>(_originalWndProc));
		SetPropW(
			_handle,
			L"WebviewInstance",
			reinterpret_cast<HANDLE>(this));

		auto token = ::EventRegistrationToken();
		_handler->controller()->add_AcceleratorKeyPressed(
			Microsoft::WRL::Callback<
				ICoreWebView2AcceleratorKeyPressedEventHandler>(
				[weak](
						ICoreWebView2Controller*,
						ICoreWebView2AcceleratorKeyPressedEventArgs *args
						) -> HRESULT {
					const auto that = weak.get();
					if (!that || !that->_interactionHandler) {
						return S_OK;
					}
					auto kind = COREWEBVIEW2_KEY_EVENT_KIND{};
					args->get_KeyEventKind(&kind);
					if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN
						|| kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN) {
						that->_interactionHandler();
					}
					return S_OK;
				}).Get(),
			&token);
	}
	if (guard) {
		for (const auto &step : base::take(_waitingForReady)) {
			v::match(step, [&](const NavigateToUrl &data) {
				navigate(data.url);
			}, [&](const NavigateToData &data) {
				navigateToData(data.id);
			}, [&](const InitScript &data) {
				init(data.script);
			}, [&](const EvalScript &data) {
				eval(data.script);
			});
			if (!guard) {
				return;
			}
		}
	}
	if (guard && _pendingFocus) {
		focus();
	}
}

bool Instance::ready() const {
	return !_failedFlag && _handle && _handler && _readyFlag;
}

void Instance::navigate(std::string url) {
	if (_failedFlag) {
		return;
	}
	if (!ready()) {
		_waitingForReady.push_back(NavigateToUrl{ std::move(url) });
		return;
	}
	const auto wide = ToWide(url);
	_handler->webview()->Navigate(wide.c_str());
}

void Instance::navigateToData(std::string id) {
	if (_failedFlag) {
		return;
	}
	if (!ready()) {
		_waitingForReady.push_back(NavigateToData{ std::move(id) });
		return;
	}
	auto full = std::string();
	full.reserve(kDataUrlPrefix.size() + id.size());
	full.append(kDataUrlPrefix);
	full.append(id);
	navigate(full);
}

void Instance::reload() {
	if (ready()) {
		_handler->webview()->Reload();
	}
}

void Instance::resizeToWindow() {
	if (!ready()) {
		return;
	}
	auto bounds = RECT{};
	GetClientRect(_handle, &bounds);
	_handler->controller()->put_Bounds(bounds);
}

void Instance::init(std::string js) {
	if (_failedFlag) {
		return;
	}
	if (!ready()) {
		_waitingForReady.push_back(InitScript{ std::move(js) });
		return;
	}
	const auto wide = ToWide(js);
	_handler->webview()->AddScriptToExecuteOnDocumentCreated(
		wide.c_str(),
		nullptr);
}

void Instance::eval(std::string js) {
	if (_failedFlag) {
		return;
	}
	if (!ready()) {
		_waitingForReady.push_back(EvalScript{ std::move(js) });
		return;
	}
	const auto wide = ToWide(js);
	_handler->webview()->ExecuteScript(wide.c_str(), nullptr);
}

void Instance::focus() {
	if (_failedFlag) {
		return;
	}
	if (_window) {
		_window->requestActivate();
	}
	if (_handle) {
		SetForegroundWindow(_handle);
		SetFocus(_handle);
	}
	if (!ready()) {
		_pendingFocus = true;
		return;
	}
	_handler->controller()->MoveFocus(
		COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

QWidget *Instance::widget() {
	return _widget.get();
}

void Instance::refreshNavigationHistoryState() {
	// Not needed here, there are events.
}

auto Instance::navigationHistoryState()
-> rpl::producer<NavigationHistoryState> {
	return (_handler && !_failedFlag)
		? _handler->navigationHistoryState()
		: rpl::single(NavigationHistoryState());
}

ZoomController *Instance::zoomController() {
	return (_handler && !_failedFlag) ? _handler->zoomController() : nullptr;
}

void Instance::setOpaqueBg(QColor opaqueBg) {
	if (_handler && !_failedFlag) {
		_handler->setOpaqueBg(opaqueBg);
	}
}

void Instance::setInteractionHandler(Fn<void()> handler) {
	_interactionHandler = std::move(handler);
}

} // namespace

bool Supported() {
	if (base::options::value<bool>(kOptionWebviewLegacyEdge)) {
		return false;
	}
	auto version = LPWSTR(nullptr);
	const auto result = GetAvailableCoreWebView2BrowserVersionString(
		nullptr,
		&version);
	return (result == S_OK);
}

std::unique_ptr<Interface> CreateInstance(Config config) {
	switch (config.network.mode) {
	case NetworkMode::Denied:
		return nullptr;
	case NetworkMode::HttpProxy:
		if (!ValidManagedProxy(config.network.proxy)
			|| HasManagedStartupOverride()) {
			return nullptr;
		}
		break;
	case NetworkMode::System:
		break;
	default:
		return nullptr;
	}
	if (!Supported()) {
		return nullptr;
	}
	auto result = std::make_unique<Instance>(std::move(config));
	return result->failed() ? nullptr : std::move(result);
}

} // namespace Webview::EdgeChromium
