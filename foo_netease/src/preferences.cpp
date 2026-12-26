#include "stdafx.h"
#include "resource.h"

#ifdef _WIN32
#include <helpers/atl-misc.h>
#include <helpers/DarkMode.h>

#include "component_log.h"
#include "cover_cache.h"
#include "song_cache.h"
#include "lyric_store.h"
#include "netease_data.h"
#include "core/api.h"
#include "login_ui.h"
#include "browse_ui.h"
#include "panel_ui.h"
#include "session.h"
#include "ui_scale.h"
#include "win_utf8.h"

#include <filesystem>
#include <shellapi.h>

namespace {

// 界面缩放档位（百分比；100 = 完全跟随系统 DPI）。
const int kScales[] = { 100, 125, 150, 175, 200 };
const int kScaleCount = static_cast<int>(sizeof(kScales) / sizeof(kScales[0]));

constexpr GUID guid_prefs_main = { 0x2ff5dddc, 0x593e, 0x4e97, { 0x8f, 0xb5, 0x97, 0x1e, 0xe7, 0x58, 0x09, 0x30 } };

void log_line(const std::string & text) {
	netease_log::write(text);
}

// 用当前登录态查一次歌曲直链，确认 VIP 音质确实生效（未登录时只会给 45 秒试听）。

//  · 构造函数接收 preferences_page_callback；
//  · 不自己 Create 窗口，preferences_page_impl<> 负责；
//  · get_wnd() 由 preferences_page_impl<> 提供。
class netease_prefs_dialog : public CDialogImpl<netease_prefs_dialog>, public preferences_page_instance {
public:
	explicit netease_prefs_dialog(preferences_page_callback::ptr callback) : m_callback(callback) {}

	enum { IDD = IDD_NETEASE_PREFS };

	t_uint32 get_state() override {
		// 必须声明 dark_mode_supported，否则暗色模式下本页会被强制转成经典配色。
		return preferences_state::dark_mode_supported;
	}
	void apply() override {}
	void reset() override {}

	BEGIN_MSG_MAP_EX(netease_prefs_dialog)
		MSG_WM_INITDIALOG(OnInitDialog)
		MSG_WM_DESTROY(OnDestroy)
		COMMAND_HANDLER_EX(IDC_NETEASE_LOGIN_BTN, BN_CLICKED, OnLogin)
		COMMAND_HANDLER_EX(IDC_NETEASE_BROWSE_BTN, BN_CLICKED, OnBrowse)
		COMMAND_HANDLER_EX(IDC_NETEASE_LOGOUT_BTN, BN_CLICKED, OnLogout)
		COMMAND_HANDLER_EX(IDC_NETEASE_CLEAR, BN_CLICKED, OnClear)
		COMMAND_HANDLER_EX(IDC_NETEASE_PANEL_BTN, BN_CLICKED, OnPanel)
		COMMAND_HANDLER_EX(IDC_NETEASE_FOLLOW_CURSOR, BN_CLICKED, OnFollowCursor)
		COMMAND_HANDLER_EX(IDC_NETEASE_COVER, CBN_SELCHANGE, OnCoverChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_COVER_SIZE, CBN_SELCHANGE, OnCoverSizeChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_CACHE_BROWSE, BN_CLICKED, OnCacheBrowse)
		COMMAND_HANDLER_EX(IDC_NETEASE_CACHE_DIR, EN_KILLFOCUS, OnCacheDirChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_CACHE_LIMIT, EN_KILLFOCUS, OnCacheLimitChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_COVER_CACHE_LIMIT, EN_KILLFOCUS, OnCoverCacheLimitChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_QUALITY, CBN_SELCHANGE, OnQualityChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_SCALE, CBN_SELCHANGE, OnScaleChanged)
		COMMAND_HANDLER_EX(IDC_NETEASE_DL_BROWSE, BN_CLICKED, OnDownloadBrowse)
		COMMAND_HANDLER_EX(IDC_NETEASE_DL_OPEN, BN_CLICKED, OnDownloadOpen)
		COMMAND_HANDLER_EX(IDC_NETEASE_DL_DIR, EN_KILLFOCUS, OnDownloadDirChanged)
		MSG_WM_VSCROLL(OnVScroll)
		MSG_WM_MOUSEWHEEL(OnMouseWheel)
	END_MSG_MAP()

private:
	BOOL OnInitDialog(CWindow, LPARAM) {
		m_dark.AddDialogWithControls(*this);

		// 分组标题与各分区文案（.rc 里只放 ASCII，中文统一在这里设）。
		SetDlgItemText(IDC_NETEASE_SEC_ACCOUNT, netease::to_wide("账号").c_str());
		SetDlgItemText(IDC_NETEASE_SEC_PLAY, netease::to_wide("播放").c_str());
		SetDlgItemText(IDC_NETEASE_SEC_COVER, netease::to_wide("封面").c_str());
		SetDlgItemText(IDC_NETEASE_SEC_DL, netease::to_wide("下载").c_str());
		SetDlgItemText(IDC_NETEASE_DL_LBL, netease::to_wide("保存位置：").c_str());
		SetDlgItemText(IDC_NETEASE_DL_BROWSE, netease::to_wide("浏览…").c_str());
		SetDlgItemText(IDC_NETEASE_DL_OPEN, netease::to_wide("打开文件夹").c_str());
		SetDlgItemText(IDC_NETEASE_DL_DIR, netease::to_wide(netease_data::download_dir()).c_str());
		SetDlgItemText(IDC_NETEASE_LOGIN_BTN, netease::to_wide("扫码登录").c_str());
		SetDlgItemText(IDC_NETEASE_BROWSE_BTN, netease::to_wide("浏览歌单").c_str());
		SetDlgItemText(IDC_NETEASE_LOGOUT_BTN, netease::to_wide("登出").c_str());
		SetDlgItemText(IDC_NETEASE_CLEAR, netease::to_wide("清除全部数据").c_str());
		SetDlgItemText(IDC_NETEASE_PANEL_BTN, netease::to_wide("打开面板").c_str());

		// 封面跟随（见 album_art_netease.cpp）：默认“面板自己决定”，组件不干预。
		SetDlgItemText(IDC_NETEASE_COVER_LBL, netease::to_wide("封面跟随：").c_str());
		const HWND coverBox = ::GetDlgItem(m_hWnd, IDC_NETEASE_COVER);
		const wchar_t * kCoverModes[3] = { L"面板自己决定（默认）", L"正在播放", L"选中项" };
		for (int i = 0; i < 3; ++i) {
			::SendMessageW(coverBox, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kCoverModes[i]));
		}
		::SendMessageW(coverBox, CB_SETCURSEL,
			netease::Session::instance().cover_follow_mode(), 0);

		// 封面尺寸：500 / 800 / 原图（默认 800，issue #5）
		SetDlgItemText(IDC_NETEASE_COVER_SIZE_LBL, netease::to_wide("封面尺寸：").c_str());
		const HWND coverSizeBox = ::GetDlgItem(m_hWnd, IDC_NETEASE_COVER_SIZE);
		const wchar_t * kCoverSizes[3] = { L"500 × 500", L"800 × 800", L"原图" };
		for (int i = 0; i < 3; ++i) {
			::SendMessageW(coverSizeBox, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kCoverSizes[i]));
		}
		{
			const int cur = netease::Session::instance().cover_size();
			const int sel = (cur == 500) ? 0 : (cur == 0 ? 2 : 1);
			::SendMessageW(coverSizeBox, CB_SETCURSEL, sel, 0);
		}

		// 缓存目录 / 容量上限
		SetDlgItemText(IDC_NETEASE_SEC_CACHE, netease::to_wide("缓存").c_str());
		SetDlgItemText(IDC_NETEASE_CACHE_DIR_LBL, netease::to_wide("缓存目录：").c_str());
		SetDlgItemText(IDC_NETEASE_CACHE_BROWSE, netease::to_wide("浏览…").c_str());
		SetDlgItemText(IDC_NETEASE_CACHE_HINT,
			netease::to_wide("（上限填 0 = 关闭并清空）").c_str());
		SetDlgItemText(IDC_NETEASE_CACHE_LIMIT_LBL, netease::to_wide("歌曲上限：").c_str());
		SetDlgItemText(IDC_NETEASE_CACHE_LIMIT_UNIT, L"MB");
		SetDlgItemText(IDC_NETEASE_COVER_CACHE_LIMIT_LBL, netease::to_wide("封面上限：").c_str());
		SetDlgItemText(IDC_NETEASE_COVER_CACHE_UNIT, L"MB");
		SetDlgItemText(IDC_NETEASE_CACHE_DIR, netease::to_wide(netease_cache::root_dir()).c_str());
		SetDlgItemText(IDC_NETEASE_CACHE_LIMIT,
			std::to_wstring(netease::Session::instance().cache_limit_mb()).c_str());
		SetDlgItemText(IDC_NETEASE_COVER_CACHE_LIMIT,
			std::to_wstring(netease::Session::instance().cover_cache_limit_mb()).c_str());

		::SetDlgItemTextW(m_hWnd, IDC_NETEASE_FOLLOW_CURSOR,
			netease::to_wide("列表光标跟随正在播放").c_str());
		::CheckDlgButton(m_hWnd, IDC_NETEASE_FOLLOW_CURSOR,
			netease_data::follow_cursor_enabled() ? BST_CHECKED : BST_UNCHECKED);
		setup_scroll();
		SetDlgItemText(IDC_NETEASE_STATUS_LBL, netease::to_wide("状态：").c_str());
		SetDlgItemText(IDC_NETEASE_ACCOUNT_LBL, netease::to_wide("账号：").c_str());
		SetDlgItemText(IDC_NETEASE_QUALITY_LBL, netease::to_wide("音质：").c_str());

		// 音质下拉框：直接用 Win32 消息，省去 WTL 控件类的转换麻烦。
		const HWND quality = ::GetDlgItem(m_hWnd, IDC_NETEASE_QUALITY);
		const std::string current = netease::Session::instance().quality();
		int selected = 0;
		for (size_t i = 0; i < netease::kQualityOptionCount; ++i) {
			const std::wstring label = netease::to_wide(netease::kQualityOptions[i].label);
			::SendMessageW(quality, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
			if (current == netease::kQualityOptions[i].level) selected = static_cast<int>(i);
		}
		::SendMessageW(quality, CB_SETCURSEL, selected, 0);

		// 界面缩放：4K 屏上默认的 DPI 缩放可能还是偏挤，这里让用户自己再加一点。
		SetDlgItemText(IDC_NETEASE_SCALE_LBL, netease::to_wide("界面缩放：").c_str());
		const HWND scaleBox = ::GetDlgItem(m_hWnd, IDC_NETEASE_SCALE);
		const int current_scale = netease_ui::user_scale_percent();
		int scale_sel = 0;
		for (int i = 0; i < kScaleCount; ++i) {
			const std::wstring label = (i == 0)
				? netease::to_wide("100%（跟随系统 DPI）")
				: (std::to_wstring(kScales[i]) + L"%");
			::SendMessageW(scaleBox, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
			if (kScales[i] == current_scale) scale_sel = i;
		}
		::SendMessageW(scaleBox, CB_SETCURSEL, scale_sel, 0);

		refresh();
		return FALSE; // 焦点由我们自己控制
	}

	void OnDestroy() {
		netease::Session::instance().clear_notify();
	}

	LRESULT OnLoginState(UINT, WPARAM, LPARAM, BOOL &) {
		refresh();
		return 0;
	}

	void OnLogin(UINT, int, CWindow) {
		netease_ui::show_login_dialog(m_hWnd);
		refresh();
	}


	void OnBrowse(UINT, int, CWindow) {
		netease_ui::show_browse_window(m_hWnd);
	}


	void OnLogout(UINT, int, CWindow) {
		netease::Session::instance().logout();
		refresh();
	}

	void OnClear(UINT, int, CWindow) {
		const std::wstring question = netease::to_wide(
			"确定要清除本地保存的登录凭据，以及组件生成的本地歌词文件吗？\n"
			"（<profile>\\lyrics 里别家的歌词不会被删）");
		if (::MessageBoxW(m_hWnd, question.c_str(), L"foo_netease", MB_YESNO | MB_ICONQUESTION) == IDYES) {
			netease::Session::instance().logout();
			netease_lyric::purge_lrc_files();
			refresh();
		}
	}



	void OnFollowCursor(UINT, int, CWindow) {
		const bool on = ::IsDlgButtonChecked(m_hWnd, IDC_NETEASE_FOLLOW_CURSOR) == BST_CHECKED;
		netease_data::set_follow_cursor_enabled(on);
		log_line(std::string("foo_netease: 光标跟随正在播放 = ") + (on ? "开" : "关"));
	}

	// 「封面跟随」下拉：面板自己决定 / 正在播放 / 选中项
	void OnCoverChanged(UINT, int, CWindow) {
		const HWND coverBox = ::GetDlgItem(m_hWnd, IDC_NETEASE_COVER);
		const int index = static_cast<int>(::SendMessageW(coverBox, CB_GETCURSEL, 0, 0));
		netease::Session::instance().set_cover_follow_mode(index);
		log_line(std::string("foo_netease: 封面跟随 = ") +
			(index == 1 ? "正在播放" : (index == 2 ? "选中项" : "面板自己决定")));
	}

	// 封面请求尺寸：500 / 800 / 原图（0）。改了立刻清掉内存里的旧尺寸封面。
	void OnCoverSizeChanged(UINT, int, CWindow) {
		const int index = static_cast<int>(::SendMessageW(
			::GetDlgItem(m_hWnd, IDC_NETEASE_COVER_SIZE), CB_GETCURSEL, 0, 0));
		const int px = (index == 0) ? 500 : (index == 2 ? 0 : 800);
		netease::Session::instance().set_cover_size(px);
		netease_cover::clear();
		log_line("foo_netease: 封面尺寸 = " +
			(px == 0 ? std::string("原图") : (std::to_string(px) + "x" + std::to_string(px))));
	}

	// 「缓存」分区：目录（浏览 / 手输）与容量上限（MB；0 = 不缓存）。
	void OnCacheBrowse(UINT, int, CWindow) {
		pfc::string8 chosen;
		if (!uBrowseForFolder(m_hWnd, "选择缓存目录", chosen)) return;
		netease::Session::instance().set_cache_dir(std::string(chosen.get_ptr()));
		SetDlgItemText(IDC_NETEASE_CACHE_DIR, netease::to_wide(netease_cache::root_dir()).c_str());
		netease_cache::maintain_async();
		log_line("foo_netease: 缓存目录 = " + netease_cache::root_dir());
	}

	void OnCacheDirChanged(UINT, int, CWindow) {
		wchar_t buffer[1024] = {};
		::GetDlgItemTextW(m_hWnd, IDC_NETEASE_CACHE_DIR, buffer, 1024);
		std::string dir = netease::to_utf8(buffer);
		while (!dir.empty() && (dir[0] == ' ' || dir[0] == '\t')) dir.erase(0, 1);
		while (!dir.empty() && (dir[dir.size() - 1] == ' ' || dir[dir.size() - 1] == '\t')) {
			dir.erase(dir.size() - 1);
		}
		const std::string old_root = netease_cache::root_dir();
		netease::Session::instance().set_cache_dir(dir);
		const std::string new_root = netease_cache::root_dir();
		if (new_root != old_root) {
			// 换了缓存目录：把旧目录里已有的歌曲/封面缓存搬到新目录（后台），别让旧缓存直接失效。
			fb2k::splitTask([old_root] {
				try {
					netease_cache::migrate_from(old_root);
				} catch (...) {
				}
			});
		}
		netease_cache::maintain_async();
		log_line("foo_netease: 缓存目录 = " + new_root);
	}

	void OnCacheLimitChanged(UINT, int, CWindow) {
		wchar_t buffer[64] = {};
		::GetDlgItemTextW(m_hWnd, IDC_NETEASE_CACHE_LIMIT, buffer, 64);
		int mb = 1024;
		const std::string text = netease::to_utf8(buffer);
		if (!text.empty()) {
			try { mb = std::stoi(text); } catch (...) { mb = 1024; }
		}
		if (mb < 0) mb = 0;
		netease::Session::instance().set_cache_limit_mb(mb);
		SetDlgItemText(IDC_NETEASE_CACHE_LIMIT, std::to_wstring(mb).c_str());
		netease_cache::maintain_async();
		log_line("foo_netease: 歌曲缓存上限 = " + std::to_string(mb) + " MB");
	}

	void OnCoverCacheLimitChanged(UINT, int, CWindow) {
		wchar_t buffer[64] = {};
		::GetDlgItemTextW(m_hWnd, IDC_NETEASE_COVER_CACHE_LIMIT, buffer, 64);
		int mb = 128;
		const std::string text = netease::to_utf8(buffer);
		if (!text.empty()) {
			try { mb = std::stoi(text); } catch (...) { mb = 128; }
		}
		if (mb < 0) mb = 0;
		netease::Session::instance().set_cover_cache_limit_mb(mb);
		SetDlgItemText(IDC_NETEASE_COVER_CACHE_LIMIT, std::to_wstring(mb).c_str());
		netease_cache::maintain_async();
		log_line("foo_netease: 封面缓存上限 = " + std::to_string(mb) + " MB");
	}

	void OnPanel(UINT, int, CWindow) {
		netease_ui::open_panel_window();
	}

	void OnQualityChanged(UINT, int, CWindow) {
		const HWND quality = ::GetDlgItem(m_hWnd, IDC_NETEASE_QUALITY);
		const int index = static_cast<int>(::SendMessageW(quality, CB_GETCURSEL, 0, 0));
		if (index >= 0 && static_cast<size_t>(index) < netease::kQualityOptionCount) {
			netease::Session::instance().set_quality(netease::kQualityOptions[index].level);
			log_line(std::string("foo_netease: 音质设置为 ") + netease::kQualityOptions[index].level);
		}
	}

	void OnScaleChanged(UINT, int, CWindow) {
		const int index = static_cast<int>(::SendMessageW(
			::GetDlgItem(m_hWnd, IDC_NETEASE_SCALE), CB_GETCURSEL, 0, 0));
		if (index < 0 || index >= kScaleCount) return;
		netease_ui::set_user_scale_percent(kScales[index]);
		// 立刻让已经打开的窗口按新缩放重排，不用重启 foobar2000。
		netease_ui::notify_scale_changed();
		log_line("foo_netease: 界面缩放设为 " + std::to_string(kScales[index]) + "%");
	}

	// 「下载」分区：保存位置。
	void OnDownloadBrowse(UINT, int, CWindow) {
		pfc::string8 chosen;
		if (!uBrowseForFolder(m_hWnd, "选择下载保存位置", chosen)) return;
		netease::Session::instance().set_download_dir(std::string(chosen.get_ptr()));
		::SetDlgItemTextW(m_hWnd, IDC_NETEASE_DL_DIR,
			netease::to_wide(netease_data::download_dir()).c_str());
		log_line("foo_netease: 下载保存位置 = " + netease_data::download_dir());
	}

	void OnDownloadOpen(UINT, int, CWindow) {
		const std::string dir = netease_data::download_dir();
		if (dir.empty()) return;
		std::error_code ec;
		std::filesystem::create_directories(std::filesystem::path(netease::to_wide(dir)), ec);
		::ShellExecuteW(nullptr, L"open", netease::to_wide(dir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
	}

	// 手输路径：失焦时存一次（EN_CHANGE 每敲一个键都写库太频繁）。
	void OnDownloadDirChanged(UINT, int, CWindow) {
		wchar_t buffer[1024] = {};
		::GetDlgItemTextW(m_hWnd, IDC_NETEASE_DL_DIR, buffer, 1024);
		std::string dir = netease::to_utf8(buffer);
		while (!dir.empty() && (dir[0] == ' ' || dir[0] == '\t')) dir.erase(0, 1);
		while (!dir.empty() && (dir[dir.size() - 1] == ' ' || dir[dir.size() - 1] == '\t')) dir.erase(dir.size() - 1);
		netease::Session::instance().set_download_dir(dir);
		log_line("foo_netease: 下载保存位置 = " + netease_data::download_dir());
	}
	// 本页内容比 foobar 给的可用高度高，自己实现竖向滚动：
	// 内容总高 400 个对话框单位，可见高度由 foobar 决定。
	static constexpr int kContentHeight = 262;
	int m_scrollY = 0;

	void setup_scroll() {
		CRect rc;
		if (!GetClientRect(&rc)) return;
		SCROLLINFO si{};
		si.cbSize = sizeof(si);
		si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
		si.nMin = 0;
		si.nMax = kContentHeight - 1;
		si.nPage = static_cast<UINT>(rc.Height());
		si.nPos = m_scrollY;
		::SetScrollInfo(m_hWnd, SB_VERT, &si, TRUE);
	}

	void scroll_to(int y) {
		CRect rc;
		if (!GetClientRect(&rc)) return;
		const int maxY = kContentHeight - rc.Height();
		if (maxY <= 0) return;
		if (y < 0) y = 0;
		if (y > maxY) y = maxY;
		const int dy = m_scrollY - y;
		if (dy == 0) return;
		m_scrollY = y;
		::ScrollWindowEx(m_hWnd, 0, dy, nullptr, nullptr, nullptr, nullptr,
			SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
		setup_scroll();
	}

	void OnVScroll(UINT code, UINT, CWindow) {
		SCROLLINFO si{};
		si.cbSize = sizeof(si);
		si.fMask = SIF_ALL;
		::GetScrollInfo(m_hWnd, SB_VERT, &si);
		int y = m_scrollY;
		switch (code) {
		case SB_LINEUP: y -= 20; break;
		case SB_LINEDOWN: y += 20; break;
		case SB_PAGEUP: y -= static_cast<int>(si.nPage); break;
		case SB_PAGEDOWN: y += static_cast<int>(si.nPage); break;
		case SB_THUMBTRACK: y = si.nTrackPos; break;
		default: break;
		}
		scroll_to(y);
	}

	BOOL OnMouseWheel(UINT, short delta, CPoint) {
		scroll_to(m_scrollY - (delta > 0 ? 60 : -60));
		return TRUE;
	}
	void refresh() {
		auto & session = netease::Session::instance();
		std::string status = netease::login_state_text(session.state());
		const std::string detail = session.status_detail();
		if (!detail.empty()) status += " —— " + detail;
		SetDlgItemText(IDC_NETEASE_STATUS, netease::to_wide(status).c_str());

		const netease::AccountInfo account = session.account();
		std::string account_text = "（未知）";
		if (account.valid) {
			account_text = account.nickname;
			if (account.uid != 0) account_text += "  (uid " + std::to_string(account.uid) + ")";
		}
		SetDlgItemText(IDC_NETEASE_ACCOUNT, netease::to_wide(account_text).c_str());

		// 登录中/已登录时不允许再次发起登录
		const netease::LoginState state = session.state();
		const bool busy = state == netease::LoginState::RequestingQr ||
			state == netease::LoginState::WaitingScan ||
			state == netease::LoginState::ScannedWaitingConfirm;
		// 已登录时也允许重新登录 / 换账号（例如换一个 VIP 账号，或 Cookie 过期后重新导入），
		// 因此这里只在「正在登录中」时禁用。
		const bool can_login = !busy;
		GetDlgItem(IDC_NETEASE_LOGIN_BTN).EnableWindow(can_login);
		GetDlgItem(IDC_NETEASE_LOGOUT_BTN).EnableWindow(state == netease::LoginState::LoggedIn);
	}

	const preferences_page_callback::ptr m_callback;
	fb2k::CDarkModeHooks m_dark;
};

class netease_prefs_page : public preferences_page_impl<netease_prefs_dialog> {
public:
	const char * get_name() override { return "网易云音乐 (Netease Cloud Music)"; }
	GUID get_guid() override { return guid_prefs_main; }
	GUID get_parent_guid() override { return preferences_page::guid_tools; }
};

static preferences_page_factory_t<netease_prefs_page> g_netease_prefs_page_factory;

} // namespace

#endif // _WIN32

