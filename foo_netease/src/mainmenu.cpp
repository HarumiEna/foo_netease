#include "stdafx.h"

#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "browse_ui.h"
#include "component_log.h"
#include "netease_data.h"
#include "panel_ui.h"
#include "session.h"

// 主菜单里不挂网易云分组：两个入口都做成「布局 → 添加」里的可停靠面板，
// 菜单栏不再多出一整组只有两项的网易云音乐入口。

namespace {

// ---------------------------------------------------------------------------
// 播放列表右键菜单：「下一首播放」。
//
// 用 SDK 的 contextmenu_item_simple，注册后 foobar2000 会把它放进播放列表/曲目的
// 右键菜单里（用户可在 参数设置 → 显示 → 快捷方式/右键菜单 里调整）。
// 行为：把选中的曲目插到"正在播放"那一条的后面；没有正在播放就插到最前面。
// ---------------------------------------------------------------------------
class netease_play_next : public contextmenu_item_simple {
public:
	unsigned get_num_items() override { return 1; }

	void get_item_name(unsigned, pfc::string_base & out) override {
		out = "下一首播放";
	}

	bool get_item_description(unsigned, pfc::string_base & out) override {
		out = "把选中的曲目插到正在播放的那一首后面";
		return true;
	}

	GUID get_item_guid(unsigned) override {
		static const GUID guid = { 0x7f1c25a4, 0x9d38, 0x4a61, { 0xb2, 0x0e, 0x51, 0x6d, 0x77, 0x9a, 0x3c, 0x18 } };
		return guid;
	}

	GUID get_parent() override { return contextmenu_groups::root; }   // 必须挂到根分组，否则不显示

	void context_command(unsigned, metadb_handle_list_cref data, const GUID &) override {
		if (data.get_count() == 0) return;
		auto pm = playlist_manager::get();
		if (!pm.is_valid()) return;
		// 走 foobar2000 自带的播放队列 —— 这才是"下一首播放"的标准做法：
		// 之前的做法是把曲目插到"正在播放"后面，但随机/乱序播放下根本轮不到它。
		for (t_size i = 0; i < data.get_count(); ++i) {
			pm->queue_add_item(data[i]);
		}
		netease_log::write("foo_netease: 右键「下一首播放」—— 已加入播放队列 " +
			std::to_string(data.get_count()) + " 首");
	}
};

static contextmenu_item_factory_t<netease_play_next> g_netease_play_next_factory;

// ---------------------------------------------------------------------------
// 播放列表右键菜单：「切换音质 ▸」。
//
// 只列**当前账号真的能播**的档位：菜单展开时按选中曲目查一次
// /weapi/song/enhance/privilege（netease_data::available_levels，按 id 缓存），
// 拿 playMaxBrLevel，再沿档位链从低到高铺开。一个都没有就整项不显示。
// 多选取交集 —— 只有所有选中曲目都支持的档位才会出现。
//
// 这里刻意用基类 contextmenu_item_v2 而不是 contextmenu_item_simple：
// 只有基类的 instantiate_item(index, data, caller) 能按选中内容**动态生成子项**；
// _simple 的 get_num_items() 拿不到选中内容，没法把不支持的档位藏起来。
// ---------------------------------------------------------------------------

const char * kSongPathPrefix = "netease://song/";

// netease://song/<id>?level=<档位>&fm=1&no=<序号> —— 只要 id 和查询串。
bool split_song_path(const char * path, int64_t & id, std::string & query) {
	id = 0;
	query.clear();
	if (!path) return false;
	const size_t plen = std::strlen(kSongPathPrefix);
	if (std::strncmp(path, kSongPathPrefix, plen) != 0) return false;
	const char * rest = path + plen;
	const char * q = std::strchr(rest, '?');
	const size_t id_len = q ? static_cast<size_t>(q - rest) : std::strlen(rest);
	if (id_len == 0) return false;
	id = std::strtoll(std::string(rest, id_len).c_str(), nullptr, 10);
	if (id <= 0) return false;
	if (q) query.assign(q + 1);
	return true;
}

// 换掉 level，其余键值（fm / no …）原样保留 —— no 丢了列表里就变成问号。
std::string path_with_level(int64_t id, const std::string & query, const std::string & level) {
	std::string out = std::string(kSongPathPrefix) + std::to_string(id) + "?level=" + level;
	size_t start = 0;
	while (start < query.size()) {
		const size_t amp = query.find('&', start);
		const std::string kv = query.substr(start,
			amp == std::string::npos ? std::string::npos : amp - start);
		if (!kv.empty() && kv.compare(0, 6, "level=") != 0) out += "&" + kv;
		if (amp == std::string::npos) break;
		start = amp + 1;
	}
	return out;
}

// 取查询串里的 level= 值。
std::string query_level(const std::string & query) {
	const size_t at = query.find("level=");
	if (at == std::string::npos) return std::string();
	const size_t begin = at + 6;
	const size_t end = query.find('&', begin);
	return query.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

int level_index(const std::string & level) {
	for (size_t i = 0; i < netease::kQualityOptionCount; ++i) {
		if (level == netease::kQualityOptions[i].level) return static_cast<int>(i);
	}
	return -1;
}

// 选中曲目**共同**支持的档位（低 → 高）；空表示这一项不该出现在菜单里。
std::vector<std::string> shared_levels(metadb_handle_list_cref data) {
	// 逐首查档位是**同步网络请求**（每首一次接口）。右键菜单打开时就会跑这段，
	// 选中几百上千首（比如整张歌单）时会卡几十秒。这里先数一下网易云曲目数量，
	// 太多就直接不显示「切换音质」——大批量换档位本来也没什么用。
	t_size netease_count = 0;
	for (t_size i = 0; i < data.get_count(); ++i) {
		int64_t id = 0;
		std::string query;
		if (split_song_path(data[i]->get_path(), id, query)) {
			if (++netease_count > 16) return {};
		}
	}
	// 构建右键菜单时**绝不联网**（issue #3）：只用已经缓存过的档位；
	// 没缓存的曲目丢给后台预取，这次先不显示「切换音质」，下次右键就有。
	std::vector<int64_t> ids;
	std::vector<int64_t> missing;
	std::set<int64_t> seen;
	for (t_size i = 0; i < data.get_count(); ++i) {
		int64_t id = 0;
		std::string query;
		if (!split_song_path(data[i]->get_path(), id, query)) continue;   // 不是网易云的曲目
		if (seen.insert(id).second) ids.push_back(id);
	}
	// 单曲右键：直接同步查一次（最多一两个请求，很快就回），保证菜单里一定有
	// 「切换音质」这一项。多选（>1 首）才走缓存 + 后台预取，避免 16 首以内又卡。
	if (ids.size() == 1) {
		const std::vector<std::string> avail = netease_data::available_levels(ids[0]);
		if (avail.empty()) return {};
		const int one = level_index(avail.back());
		if (one < 0) return {};
		std::vector<std::string> out;
		for (int i = 0; i <= one; ++i) out.push_back(netease::kQualityOptions[i].level);
		return out;
	}
	int top = -1;
	for (int64_t id : ids) {
		std::vector<std::string> avail;
		if (!netease_data::cached_levels(id, avail)) {
			missing.push_back(id);
			continue;
		}
		if (avail.empty()) return {};   // 已知不可切换（云盘 / 无权限）
		const int one = level_index(avail.back());
		if (one < 0) return {};
		if (top < 0 || one < top) top = one;
	}
	if (!missing.empty()) {
		netease_data::prefetch_levels_async(missing);
		return {};   // 后台查完，下次右键立刻能看到
	}
	if (ids.empty() || top < 0) return {};
	std::vector<std::string> out;
	for (int i = 0; i <= top; ++i) out.push_back(netease::kQualityOptions[i].level);
	return out;
}

// 选中曲目当前一致的档位；不一致返回空（那种情况不打勾）。
std::string common_level(metadb_handle_list_cref data) {
	std::string cur;
	bool first = true;
	for (t_size i = 0; i < data.get_count(); ++i) {
		int64_t id = 0;
		std::string query;
		if (!split_song_path(data[i]->get_path(), id, query)) continue;
		const std::string one = query_level(query);
		if (first) { cur = one; first = false; }
		else if (cur != one) return std::string();
	}
	return cur;
}

// 把选中条目换成 level：**原地替换**（playlist_replace_item），位置和顺序都不变。
void apply_level(metadb_handle_list_cref data, const std::string & level) {
	auto pm = playlist_manager::get();
	if (!pm.is_valid()) return;
	const t_size active = pm->get_active_playlist();
	if (active == pfc::infinite_size) return;

	// 换档位 = 换直链，正在播的那条必须重新打开。先把"播到哪儿了"记下来。
	auto pc = playback_control::get();
	metadb_handle_ptr now;
	if (pc.is_valid()) pc->get_now_playing(now);
	const bool was_playing = pc.is_valid() && pc->is_playing();
	const double resume_at = was_playing ? pc->playback_get_position() : 0.0;

	const t_size count = pm->playlist_get_item_count(active);
	bit_array_bittable changed_mask(count);
	metadb_handle_list reload;
	t_size replay_at = pfc::infinite_size;
	std::string replay_path;
	size_t changed = 0;
	for (t_size i = 0; i < count; ++i) {
		metadb_handle_ptr h = pm->playlist_get_item_handle(active, i);
		bool selected = false;
		for (t_size j = 0; j < data.get_count(); ++j) {
			if (data[j] == h) { selected = true; break; }
		}
		if (!selected) continue;
		int64_t id = 0;
		std::string query;
		if (!split_song_path(h->get_path(), id, query)) continue;
		if (query_level(query) == level) continue;   // 已经是这一档，不用动
		const std::string path = path_with_level(id, query, level);
		// 用 replace_path 系列建新句柄：它沿用原句柄的 subsong，路径之外的
		// 身份信息不会丢。别用 handle_create(path,0) 从零造一个。
		metadb_handle_ptr nh;
		metadb::get()->handle_create_replace_path_canonical(nh, h, path.c_str());
		if (!nh.is_valid()) continue;
		if (pm->playlist_replace_item(active, i, nh)) {
			changed_mask.set(i, true);
			reload.add_item(nh);
			++changed;
			if (now.is_valid() && h == now) { replay_at = i; replay_path = path; }
		}
	}
	if (changed) {
		// 换掉句柄后光标/选中会留在旧句柄上，按新句柄重新选一遍（只动我们改过的条目）。
		pm->playlist_set_selection(active, changed_mask, changed_mask);
		// 新句柄的元数据**框架不会自己去读**（插入曲目时也是我们显式读的）。
		// 不读的话列表里标题会退化成路径里的那串数字、其余列全是问号。
		auto io = metadb_io_v2::get();
		if (io.is_valid()) {
			io->load_info_async(reload, metadb_io::load_info_force, nullptr,
				metadb_io_v2::op_flag_silent | metadb_io_v2::op_flag_background, nullptr);
		}
	}
	// 正在播的那条换完要接着播；进度交给播放回调，等这条真的起来了再跳回去。
	if (replay_at != pfc::infinite_size) {
		if (was_playing && resume_at > 0.5) {
			netease_data::set_resume_position(replay_path, resume_at);
		}
		pm->playlist_set_focus_item(active, replay_at);
		pm->activeplaylist_execute_default_action(replay_at);
	}
	netease_log::write("foo_netease: 右键「切换音质」→ " + level +
		"，改写 " + std::to_string(changed) + " 条" +
		(replay_at != pfc::infinite_size ? "（正在播放的那条已重开）" : ""));
}

// 单个档位的叶子项。
class quality_leaf_node : public contextmenu_item_node_leaf {
public:
	quality_leaf_node(std::string level, std::string label, bool checked)
		: m_level(std::move(level)), m_label(std::move(label)), m_checked(checked) {}

	bool get_display_data(pfc::string_base & out, unsigned & flags,
		metadb_handle_list_cref, const GUID &) override {
		out = m_label.c_str();
		flags = m_checked
			? (contextmenu_item_simple::FLAG_RADIOCHECKED | contextmenu_item_simple::FLAG_CHECKED)
			: 0u;
		return true;
	}

	void execute(metadb_handle_list_cref data, const GUID &) override {
		apply_level(data, m_level);
	}

	bool get_description(pfc::string_base & out) override {
		out = ("换成「" + m_label + "」播放选中的曲目").c_str();
		return true;
	}

	GUID get_guid() override { return pfc::guid_null; }
	bool is_mappable_shortcut() override { return false; }

private:
	std::string m_level;
	std::string m_label;
	bool m_checked = false;
};

// 「切换音质」这个弹出项本身；子项按选中曲目现算。
class quality_popup_node : public contextmenu_item_node_root_popup {
public:
	explicit quality_popup_node(metadb_handle_list_cref data) {
		m_levels = shared_levels(data);
		if (m_levels.empty()) return;
		const std::string cur = common_level(data);
		m_leaves.reserve(m_levels.size());
		for (const std::string & lv : m_levels) {
			std::string label;
			for (size_t i = 0; i < netease::kQualityOptionCount; ++i) {
				if (lv == netease::kQualityOptions[i].level) { label = netease::kQualityOptions[i].label; break; }
			}
			m_leaves.emplace_back(lv, label, !cur.empty() && cur == lv);
		}
	}

	t_size get_children_count() override { return m_leaves.size(); }

	contextmenu_item_node * get_child(t_size index) override {
		return index < m_leaves.size() ? &m_leaves[index] : nullptr;
	}

	bool get_display_data(pfc::string_base & out, unsigned & flags,
		metadb_handle_list_cref, const GUID &) override {
		if (m_levels.empty()) return false;   // 没有可选项：整项不显示
		out = "切换音质";
		flags = 0;
		return true;
	}

	bool get_description(pfc::string_base & out) override {
		out = "换成这首歌当前能播的其它音质（只列出真的能选的档位）";
		return true;
	}

	GUID get_guid() override { return pfc::guid_null; }
	bool is_mappable_shortcut() override { return false; }

private:
	std::vector<std::string> m_levels;
	std::vector<quality_leaf_node> m_leaves;
};

class netease_quality_switch : public contextmenu_item_v2 {
public:
	unsigned get_num_items() override { return 1; }

	GUID get_item_guid(unsigned) override {
		static const GUID guid = { 0x3d6a5f21, 0x8c74, 0x4b0e, { 0x9e, 0x2a, 0x66, 0x1d, 0x4f, 0x83, 0xb7, 0x52 } };
		return guid;
	}

	void get_item_name(unsigned, pfc::string_base & out) override {
		out = "切换音质";
	}

	bool get_item_description(unsigned, pfc::string_base & out) override {
		out = "把选中的曲目换成指定的音质（只列出当前账号能播的档位）";
		return true;
	}

	t_enabled_state get_enabled_state(unsigned) override { return contextmenu_item::DEFAULT_ON; }

	GUID get_parent() override { return contextmenu_groups::root; }

	contextmenu_item_node_root * instantiate_item(unsigned, metadb_handle_list_cref data,
		const GUID &) override {
		return new quality_popup_node(data);
	}

	// 子项是动态生成的、没有稳定 GUID，所以不支持从快捷键列表直接执行。
	void item_execute_simple(unsigned, const GUID &, metadb_handle_list_cref, const GUID &) override {}
};

static contextmenu_item_factory_t<netease_quality_switch> g_netease_quality_switch_factory;

// ---------------------------------------------------------------------------
// 播放列表右键菜单：「下载」。
//
// 把选中的网易云曲目下载到「设置 → 下载 → 保存位置」（默认 <音乐>\网易云音乐），
// 档位用设置里的音质。非网易云的条目自动跳过；同一首正在下载时不会重复受理。
// ---------------------------------------------------------------------------
// 叶子节点：只有选中的条目里真有网易云曲目时才显示（本地文件不显示）。
class download_leaf_node : public contextmenu_item_node_root_leaf {
public:

	bool get_display_data(pfc::string_base & out, unsigned & flags,
		metadb_handle_list_cref data, const GUID &) override {
		bool any = false;
		for (t_size i = 0; i < data.get_count() && !any; ++i) {
			int64_t id = 0;
			std::string query;
			any = split_song_path(data[i]->get_path(), id, query);
		}
		if (!any) return false;   // 选中的全是本地/非网易云条目：整项不出现
		out = "下载";
		flags = 0;
		return true;
	}

	bool get_description(pfc::string_base & out) override {
		out = "把选中的网易云曲目下载到设置的保存位置";
		return true;
	}

	void execute(metadb_handle_list_cref data, const GUID &) override {
		std::vector<int64_t> ids;
		std::set<int64_t> seen;
		for (t_size i = 0; i < data.get_count(); ++i) {
			int64_t id = 0;
			std::string query;
			if (!split_song_path(data[i]->get_path(), id, query)) continue;
			if (seen.insert(id).second) ids.push_back(id);
		}
		if (ids.empty()) return;
		const size_t started = netease_data::start_downloads(ids);
		netease_log::write("foo_netease: 右键「下载」—— 受理 " + std::to_string(started) +
			" 首（选中 " + std::to_string(ids.size()) + " 首网易云曲目）");
		if (started == 0) {
			popup_message::g_show("这些曲目已经在下载了。", "网易云音乐");
		}
	}

	GUID get_guid() override { return pfc::guid_null; }
	bool is_mappable_shortcut() override { return false; }
};

// ---------------------------------------------------------------------------
// 播放列表右键菜单：「下载」。
//
// 用 contextmenu_item_v2 + 自定义叶子节点：只有选中项里含网易云曲目时才出现，
// 本地文件（没有 netease:// 路径）不会看到这一项。
// ---------------------------------------------------------------------------
class netease_download_item : public contextmenu_item_v2 {
public:
	unsigned get_num_items() override { return 1; }

	GUID get_item_guid(unsigned) override {
		static const GUID guid = { 0x4a7b93e1, 0x2c58, 0x4d10, { 0x8f, 0x63, 0x71, 0xc4, 0x5a, 0x0e, 0x9b, 0x27 } };
		return guid;
	}

	void get_item_name(unsigned, pfc::string_base & out) override { out = "下载"; }

	bool get_item_description(unsigned, pfc::string_base & out) override {
		out = "把选中的网易云曲目下载到设置的保存位置";
		return true;
	}

	t_enabled_state get_enabled_state(unsigned) override { return contextmenu_item::DEFAULT_ON; }

	GUID get_parent() override { return contextmenu_groups::root; }

	contextmenu_item_node_root * instantiate_item(unsigned, metadb_handle_list_cref,
		const GUID &) override {
		return new download_leaf_node();
	}

	void item_execute_simple(unsigned, const GUID &, metadb_handle_list_cref, const GUID &) override {}
};

static contextmenu_item_factory_t<netease_download_item> g_netease_download_item_factory;



// ---------------------------------------------------------------------------
// 原版「播放列表管理器」右键菜单：「重查网易云音源状态」。
//
// 用 contextmenu_item_v2 + caller 判断：只在 caller_playlist_manager 时显示，
// 其它右键菜单（歌曲列表等）里不出现。点击后对选中播放列表里的网易云曲目
// （如果框架把条目传进来的话）强制重查；否则重查所有播放列表里的网易云曲目。
// ---------------------------------------------------------------------------
class playlist_manager_recheck_leaf : public contextmenu_item_node_root_leaf {
public:
	bool get_display_data(pfc::string_base & out, unsigned & flags,
		metadb_handle_list_cref data, const GUID & caller) override {
		// 实测：右键歌单（播放列表）时 caller 是**空 GUID**、data 是整张歌单的条目；
		// 歌曲右键则是 caller_active_playlist_selection。所以这里只对
		// caller_playlist_manager 或空 caller 显示 —— 歌曲右键里不会出现。
		const bool from_playlist =
			caller == contextmenu_item::caller_playlist_manager || caller == pfc::guid_null;
		if (!from_playlist) return false;
		out = "重查网易云音源状态";
		flags = 0;
		return true;
	}

	bool get_description(pfc::string_base & out) override {
		out = "重新查询播放列表里网易云曲目有没有音源（忽略 5 分钟冷却）";
		return true;
	}

	void execute(metadb_handle_list_cref data, const GUID &) override {
		std::vector<int64_t> ids;
		std::set<int64_t> seen;
		for (t_size i = 0; i < data.get_count(); ++i) {
			int64_t id = 0;
			std::string query;
			if (!split_song_path(data[i]->get_path(), id, query)) continue;
			if (seen.insert(id).second) ids.push_back(id);
		}
		netease_log::write("foo_netease: 播放列表管理器右键「重查网易云音源状态」—— " +
			(ids.empty() ? std::string("重查全部播放列表") : ("重查 " + std::to_string(ids.size()) + " 首")));
		if (!ids.empty()) {
			netease_data::recheck_songs(ids);
		} else {
			netease_data::recheck_playlist_sources(nullptr);
		}
	}

	GUID get_guid() override { return pfc::guid_null; }
	bool is_mappable_shortcut() override { return false; }
};

class netease_playlist_manager_recheck : public contextmenu_item_v2 {
public:
	unsigned get_num_items() override { return 1; }

	GUID get_item_guid(unsigned) override {
		static const GUID guid = { 0x5b8a2c71, 0x4e93, 0x4d2a, { 0x9f, 0x16, 0x3a, 0x77, 0xc2, 0x48, 0x60, 0x1d } };
		return guid;
	}

	void get_item_name(unsigned, pfc::string_base & out) override { out = "重查网易云音源状态"; }

	bool get_item_description(unsigned, pfc::string_base & out) override {
		out = "重新查询播放列表里网易云曲目有没有音源（忽略 5 分钟冷却）";
		return true;
	}

	t_enabled_state get_enabled_state(unsigned) override { return contextmenu_item::DEFAULT_ON; }

	GUID get_parent() override { return contextmenu_groups::root; }

	contextmenu_item_node_root * instantiate_item(unsigned, metadb_handle_list_cref,
		const GUID &) override {
		return new playlist_manager_recheck_leaf();
	}

	void item_execute_simple(unsigned, const GUID &, metadb_handle_list_cref, const GUID &) override {}
};

static contextmenu_item_factory_t<netease_playlist_manager_recheck> g_netease_playlist_manager_recheck_factory;

} // namespace

