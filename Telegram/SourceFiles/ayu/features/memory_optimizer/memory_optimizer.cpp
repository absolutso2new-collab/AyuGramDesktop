// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/memory_optimizer/memory_optimizer.h"

#include "ayu/ayu_settings.h"
#include "ayu/data/ayu_database.h"
#include "ayu/features/filters/filters_cache_controller.h"
#include "base/timer.h"
#include "calls/calls_instance.h"
#include "core/application.h"
#include "data/data_session.h"
#include "main/main_account.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "window/main_window.h"
#include "window/window_controller.h"

#include <crl/crl_async.h>
#include <QtGui/QPixmapCache>

#include <atomic>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>
#endif // Q_OS_WIN

namespace AyuFeatures::MemoryOptimizer {
namespace {

constexpr auto kSleepDelay = crl::time(30 * 1000);
constexpr auto kPeriodicTrimInterval = crl::time(5 * 60 * 1000);
constexpr auto kActivePixmapCacheLimitKb = 16 * 1024;
constexpr auto kDefaultPixmapCacheLimitKb = 10 * 1024;

#ifdef Q_OS_WIN

struct WinPowerThrottlingState {
	ULONG Version;
	ULONG ControlMask;
	ULONG StateMask;
};

constexpr auto kWinProcessPowerThrottling = static_cast<PROCESS_INFORMATION_CLASS>(4);
constexpr auto kWinPowerThrottlingVersion = ULONG(1);
constexpr auto kWinPowerThrottlingExecutionSpeed = ULONG(0x1);

using SetProcessInformationFn = BOOL(WINAPI *)(
	HANDLE,
	PROCESS_INFORMATION_CLASS,
	LPVOID,
	DWORD);

void SetEfficiencyMode(bool enabled) {
	static const auto fn = []() -> SetProcessInformationFn {
		const auto kernel32 = GetModuleHandleW(L"kernel32.dll");
		if (!kernel32) {
			return nullptr;
		}
		return reinterpret_cast<SetProcessInformationFn>(
			GetProcAddress(kernel32, "SetProcessInformation"));
	}();
	if (!fn) {
		return;
	}

	WinPowerThrottlingState state{};
	state.Version = kWinPowerThrottlingVersion;
	state.ControlMask = kWinPowerThrottlingExecutionSpeed;
	state.StateMask = enabled ? kWinPowerThrottlingExecutionSpeed : 0;
	fn(
		GetCurrentProcess(),
		kWinProcessPowerThrottling,
		&state,
		sizeof(state));
}

void ReleaseHeapMemory() {
	_heapmin();
}

void TrimWorkingSet() {
	SetProcessWorkingSetSize(
		GetCurrentProcess(),
		static_cast<SIZE_T>(-1),
		static_cast<SIZE_T>(-1));
}

#else // Q_OS_WIN

void SetEfficiencyMode(bool) {
}

void ReleaseHeapMemory() {
}

void TrimWorkingSet() {
}

#endif // Q_OS_WIN

class Controller final {
public:
	Controller()
	: _sleepTimer([=] { enterBackgroundSleep(); })
	, _periodicTimer([=] { enterBackgroundSleep(); }) {
	}

	void init() {
		if (_initialized) {
			return;
		}
		_initialized = true;

		applyActiveLimits();

		auto &settings = AyuSettings::getInstance();
		settings.backgroundSleepModeChanges(
		) | rpl::on_next([=](bool enabled) {
			applyActiveLimits();
			if (!enabled) {
				exitBackgroundSleep();
			} else if (areAllWindowsHidden()) {
				scheduleSleep();
			}
		}, _lifetime);

		auto &calls = Core::App().calls();
		calls.currentCallValue(
		) | rpl::on_next([=](Calls::Call *call) {
			handleCallStateChanged(call != nullptr);
		}, _lifetime);

		calls.currentGroupCallValue(
		) | rpl::on_next([=](Calls::GroupCall *call) {
			handleCallStateChanged(call != nullptr);
		}, _lifetime);

		Core::App().appDeactivatedValue(
		) | rpl::on_next([=](bool deactivated) {
			if (deactivated && areAllWindowsHidden()) {
				scheduleSleep();
			} else if (!deactivated && !areAllWindowsHidden()) {
				exitBackgroundSleep();
			}
		}, _lifetime);
	}

	void onWindowHidden() {
		if (!isEnabled()) {
			return;
		}
		if (areAllWindowsHidden()) {
			scheduleSleep();
		}
	}

	void onWindowShown() {
		exitBackgroundSleep();
	}

private:
	[[nodiscard]] bool isEnabled() const {
		return Core::IsAppLaunched()
			&& !Core::Quitting()
			&& AyuSettings::getInstance().backgroundSleepMode();
	}

	[[nodiscard]] bool areAllWindowsHidden() const {
		if (!Core::IsAppLaunched() || Core::Quitting()) {
			return false;
		}
		const auto &stack = Core::App().windowStack();
		if (stack.empty()) {
			return true;
		}
		for (const auto &window : stack) {
			const auto widget = window->widget();
			if (widget->isVisible() && !widget->isMinimized()) {
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] bool hasActiveCall() const {
		if (!Core::IsAppLaunched() || Core::Quitting()) {
			return false;
		}
		const auto &calls = Core::App().calls();
		return calls.inCall()
			|| calls.inGroupCall()
			|| (calls.currentCall() != nullptr)
			|| (calls.currentGroupCall() != nullptr);
	}

	void applyActiveLimits() {
		if (AyuSettings::getInstance().backgroundSleepMode()) {
			QPixmapCache::setCacheLimit(kActivePixmapCacheLimitKb);
		} else {
			QPixmapCache::setCacheLimit(kDefaultPixmapCacheLimitKb);
		}
	}

	void handleCallStateChanged(bool active) {
		if (active || hasActiveCall()) {
			if (_efficiencyActive) {
				SetEfficiencyMode(false);
				_efficiencyActive = false;
			}
		} else if (isEnabled() && areAllWindowsHidden()) {
			scheduleSleep();
		}
	}

	void scheduleSleep() {
		if (!isEnabled()) {
			return;
		}
		if (!_sleepTimer.isActive()) {
			_sleepTimer.callOnce(kSleepDelay);
		}
	}

	void enterBackgroundSleep() {
		if (!isEnabled()
			|| !Core::App().domain().started()
			|| !areAllWindowsHidden()) {
			return;
		}

		for (const auto &entry : Core::App().domain().accounts()) {
			const auto &account = entry.account;
			if (account && !account->destroyingSession()) {
				if (const auto session = account->maybeSession()) {
					session->data().unloadAllHeavyViewParts();
				}
			}
		}

		QPixmapCache::clear();
		FiltersCacheController::clearResults();

		const auto inCall = hasActiveCall();
		static std::atomic<bool> bgShrinkInProgress{false};
		if (!bgShrinkInProgress.exchange(true)) {
			const auto releaseHeap = !inCall;
			crl::async([releaseHeap] {
				if (!Core::Quitting()) {
					AyuDatabase::shrinkMemory();
					if (releaseHeap) {
						ReleaseHeapMemory();
					}
				}
				bgShrinkInProgress.store(false);
			});
		}

		if (inCall) {
			if (_efficiencyActive) {
				SetEfficiencyMode(false);
				_efficiencyActive = false;
			}
			if (!_trimmedInCurrentSleep) {
				TrimWorkingSet();
				_trimmedInCurrentSleep = true;
			}
		} else {
			TrimWorkingSet();
			_trimmedInCurrentSleep = true;
			if (!_efficiencyActive) {
				SetEfficiencyMode(true);
				_efficiencyActive = true;
			}
		}

		if (!_periodicTimer.isActive()) {
			_periodicTimer.callEach(kPeriodicTrimInterval);
		}
	}

	void exitBackgroundSleep() {
		_sleepTimer.cancel();
		_periodicTimer.cancel();
		_trimmedInCurrentSleep = false;
		if (_efficiencyActive) {
			SetEfficiencyMode(false);
			_efficiencyActive = false;
		}
	}

	bool _initialized = false;
	bool _efficiencyActive = false;
	bool _trimmedInCurrentSleep = false;
	base::Timer _sleepTimer;
	base::Timer _periodicTimer;
	rpl::lifetime _lifetime;
};

Controller &Instance() {
	static Controller instance;
	return instance;
}

} // namespace

void initialize() {
	Instance().init();
}

void onWindowHidden() {
	Instance().onWindowHidden();
}

void onWindowShown() {
	Instance().onWindowShown();
}

} // namespace AyuFeatures::MemoryOptimizer
