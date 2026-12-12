/* 3Danmu:非官方视频客户端,运行在自制系统的 3DS 上
 *
 * 操作:
 *   十字键上下   选择视频
 *   A           播放(播放中 A 暂停 / B 退出)
 *   Y           搜索
 *   L / R       上一页 / 下一页
 *   SELECT      回到热门
 *   START       退出程序
 */
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ui.h"
#include "net.h"
#include "bili.h"
#include "player.h"
#include "thread_util.h"
#include "danmaku.h"
#include "ime.h"
#include "settings.h"
#include "thumb.h"
#include "subtitle.h"
#include "coin3d.h"
#include "relay_config.h"
#include "docs.h"
#include "vendor/qrcodegen.h"

#define MAX_LIST 20

/* 加大主线程栈(默认 32KB,ffmpeg 解码 + 深调用链不够用) */
unsigned int __stacksize__ = 256 * 1024;

/* 【线性堆必须显式声明,且预算里要算上字体】
 * 线性堆(linearAlloc)装的是所有要给硬件看的缓冲。完整清单(实测):
 *   字体图集       8.2MB  ← C2D_FontLoad 把字形表当纹理放这里!
 *                          (曾经漏算它,14MB 的线性堆被字体吃掉大半,
 *                           MVD 连 2.4MB 输入缓冲都分不出来,硬解全灭)
 *   MVD 工作区     5~7MB
 *   MVD 输入/输出  2.4MB
 *   视频纹理+vout  2.0MB
 *   音频/封面      0.5MB
 *   合计峰值      ~20MB
 * CIA 的默认划分远小于此;.3dsx 由 Homebrew Launcher 决定(其 env 参数
 * 优先于本变量,所以这里改大不影响 3dsx)。
 * 25MB 是为了 480P 硬解:L3.1 工作区约 8.5MB,加上字体 8.2 和其余缓冲,
 * 22MB 差一口气。普通堆拿剩下的(约 64-13-25=26MB),硬解路径下 ffmpeg
 * 只做解封装,足够;软解路径帧缓冲也在堆里,实测同样够用。 */
u32 __ctru_linear_heap_size = 25 * 1024 * 1024;

typedef enum { MODE_POPULAR, MODE_RECOMMEND, MODE_SEARCH,
               MODE_HISTORY, MODE_FAV, MODE_TOVIEW } ListMode;

static BiliVideo s_list[MAX_LIST];
/* 【为什么要多一份 10KB 的暂存】接口层一进来就把 *count 清零、再逐条填,
 * 而那时旧的一页还画在屏幕上。直接写 s_list 的话,翻页途中 s_count 会短暂
 * 归零 —— 上屏于是露出居中的「加载中」,下屏跳出「加载失败?按 A 重试」,
 * 都不是真的。拉到暂存里、成功了才整体换上,翻页就只是某一帧换成新的一页。
 * 20 条 x ~0.5KB,买得起;顺带让 B 取消变成真的无损。 */
static BiliVideo s_stage[MAX_LIST];
static int s_stage_n;
static int  s_count = 0;
static int  s_sel = 0;
static float s_scroll = 0.0f;       /* 列表滚动偏移(显示值,像素) */
static float s_scroll_t = 0.0f;     /* 滚动目标值:输入写这里,显示值每帧缓动跟随 */
#define ROW_H       68.0f           /* 图文卡片行高(62px 卡片 + 6px 间距, 3 张卡完整落于 240px 内) */
#define LIST_CLIP_Y 28.0f           /* Scissor 裁剪起点(紧贴 26px 顶栏 + 1px 底边下方) */
#define LIST_Y      32.0f           /* 首张卡片起始 Y(与顶栏底边留出 4~5px 间距, 选中粉边完整可见) */
#define LIST_H      (240.0f - LIST_Y)
static int  s_page = 1;
/* 已知的最后一页(0 = 还不知道)。热门只有 22 页左右、收藏夹按实际条数,
 * 而接口不会提前告诉你 —— 只能翻到空页那一下才知道。记住它,是为了
 * 之后再按 R 不必再发一次注定为空的请求。换频道/换关键词要清零。 */
static int  s_page_end = 0;
typedef enum {
	MENU_CARD_RCMD = 0,   /* 0: 推荐 (左上) */
	MENU_CARD_HOT,        /* 1: 热门 (右上) */
	MENU_CARD_HIST,       /* 2: 历史 (中左) */
	MENU_CARD_FAV,        /* 3: 收藏 (中右) */
	MENU_CARD_SET,        /* 4: 设置 (左下) */
	MENU_CARD_LATER,      /* 5: 稍后再看 (右下) */
	MENU_CARD_COUNT
} MenuCardId;

static const MenuCardId s_menu_order[MENU_CARD_COUNT] = {
	MENU_CARD_RCMD,
	MENU_CARD_HOT,
	MENU_CARD_HIST,
	MENU_CARD_FAV,
	MENU_CARD_SET,
	MENU_CARD_LATER,
};

static ListMode s_mode = MODE_POPULAR;     /* 默认聚焦热门 */
static int s_menu_active = MENU_CARD_HOT;  /* 当前上屏已加载的频道索引 (0..5) */
static int s_menu_focus  = MENU_CARD_HOT;  /* 方向键左右预选的光标索引 (0..5) */

static int menu_idx_from_mode(ListMode m) {
	switch (m) {
	case MODE_RECOMMEND: return MENU_CARD_RCMD;
	case MODE_POPULAR:   return MENU_CARD_HOT;
	case MODE_HISTORY:   return MENU_CARD_HIST;
	case MODE_FAV:       return MENU_CARD_FAV;
	case MODE_TOVIEW:    return MENU_CARD_LATER;
	default:             return s_menu_active;
	}
}

static void sync_menu_active_and_focus(void) {
	s_menu_active = menu_idx_from_mode(s_mode);
	s_menu_focus  = s_menu_active;
}
static char s_keyword[128] = {0};
static char s_status[192] = "";

#define MAX_FAV_FOLDERS 32
static BiliFavFolder s_fav_folders[MAX_FAV_FOLDERS];
static int     s_fav_nfolders = 0;
static int64_t s_fav_media_id = 0;
static char    s_fav_title[64] = "";
static bool    s_fav_has_more = true;
static bool    s_in_fav_pick = false;
static int     s_fav_pick_sel = 0;
static PlaylistContext s_playlist;
static int     s_playlist_next_idx = -1;
/* 名字以数字开头,所以宏名不能叫 3DANMU_VERSION(C 标识符不许数字打头) */
#define APP_VERSION "1.2.0"

/* ---------- 分 P ----------
 * 200 是务实的上限:课程/合集偶尔上百 P,再多就不该在掌机上翻了。
 * 放文件作用域而不是栈上——一条 BiliPage 约 112 字节,200 条 22KB,
 * 而这条调用链底下还压着整个播放器。 */
#define MAX_PAGES 200
static BiliPage s_pages[MAX_PAGES];
static int s_npages = 0;
/* 给播放器的选集列表。播放器只读不存,所以这两个数组必须活得比播放久 ——
 * 放文件作用域,别改成栈上的临时变量。 */
static char  s_pg_label[MAX_PAGES][72];
static const char *s_pg_labelp[MAX_PAGES];
static int   s_pg_dur[MAX_PAGES];

static bool g_danmaku = true;       /* 设置:弹幕开关 */
/* 清晰度。B 站的 qn 编号:16=360P 32=480P。
 * 【别再加 240P(qn=6)】试过,撤了:**绝大多数视频根本不提供这一档**,
 * 接口不会报错,而是默默返回 360P —— 设置页显示「240P」而实际是 360P,
 * 用户只会觉得「选了没用」。一个大部分时候什么都不做的选项,
 * 比没有这个选项更糟。相关的判断留在 log_quality 里(bili.c),
 * 哪天 B 站放开了能一眼看出来。 */
static int  g_qn = 16;
#define QN_360 16
#define QN_480 32
/* 老 3DS 固定锁定 360P (qn=16),禁止切换 480P 以防软解卡顿或内存溢出 */
static bool g_force_sw = false;     /* 设置:强制软解 */
static bool s_in_settings = false;  /* 当前在设置页 */
static bool s_want_login = false;   /* 从设置页触发扫码登录 */
static bool s_want_relay_menu = false;
static bool s_show_first_guide = false;
static bool s_debug_ui = false;

/* 下屏 console 只支持 ASCII:log 打英文,中文状态只画在上屏 */
static char s_busy[128] = "";  /* 状态条:正在做什么 / 上次失败原因(空=空闲) */

static void set_status(const char *ui_utf8, const char *log_ascii) {
	snprintf(s_status, sizeof(s_status), "%s", ui_utf8);
	if (log_ascii) printf("%s\n", log_ascii);
}

static void busy_frame(const char *msg);   /* 定义在下面 */
static int  run_bg(int (*fn)(void *), void *arg, const char *msg);  /* 同上 */
static bool s_job_cancelled;   /* 上一次 run_bg 是否被 B 掐掉,定义在下面 */

/* 列表加载最多试几次(含第一次)。3 次、退避 0.8s+1.6s —— 再多就该让
 * 用户自己决定了:接口真的挂了的话,机器替他干等只是把失败拖得更久。 */
#define LIST_RETRY_MAX 3

/* 后台作业的参数。这几个调用都在主线程上串行发起,同一时刻只有一个
 * 在跑,所以用文件作用域的变量传参最省事 —— 不必为每种作业各建一个结构。 */
static const char *s_job_bvid;
static int64_t s_job_cid;
static char *s_job_url;
static int s_job_qn;
static int64_t s_job_timelength_ms;

static int pagelist_job(void *u) {
	(void)u;
	return bili_pagelist(s_job_bvid, s_pages, MAX_PAGES, &s_npages);
}
static int playurl_job(void *u) {
	(void)u;
	return bili_get_play_url_ex(s_job_bvid, s_job_cid, s_job_qn,
	                            s_job_url, 2048, &s_job_timelength_ms);
}

/* 列表拉取的实体。放到后台线程上跑,主线程照常画帧 —— 直接在主线程调
 * 会冻住整整一秒(实测接口 0.8~1.1s),那一秒和死机分不出来。 */
static int list_fetch_job(void *unused) {
	(void)unused;
	switch (s_mode) {
	case MODE_SEARCH:  return bili_search(s_keyword, s_page, s_stage, MAX_LIST, &s_stage_n);
	case MODE_RECOMMEND: return bili_recommend(s_page, s_stage, MAX_LIST, &s_stage_n);
	case MODE_HISTORY: return bili_history(s_page, s_stage, MAX_LIST, &s_stage_n);
	case MODE_FAV:     return bili_fav_list(s_fav_media_id, s_page, s_stage, MAX_LIST, &s_stage_n, &s_fav_has_more);
	case MODE_TOVIEW:  return bili_toview(s_page, s_stage, MAX_LIST, &s_stage_n);
	default:           return bili_popular(s_page, s_stage, MAX_LIST, &s_stage_n);
	}
}

static void load_list(void) {
	/* 【末页信息收在这一处判定】换频道、换关键词、重新搜索……每条路径
	 * 都会把 s_page 归 1,所以"回到第一页"就是"换了一批内容"的充要条件。
	 * 分散到那 9 个赋值点各写一句,必然漏 —— 这一版就当场漏了两个
		 * 同一条规矩写在多处、漏在某处,今天已经在线程回收上栽过一次了。 */
	if (s_page == 1) s_page_end = 0;
	set_status("加载中...", "loading...");
	/* 【翻页时别清屏】先画一帧:**列表原样留着**,只在下屏状态条上提示。
	 * 原来这里把整个上屏清成一句「加载中…」,翻一页闪一次白 ——
	 * 而列表内容其实还在,清掉它只是让人以为东西没了。
	 * 首次加载是例外(还没有列表可留),那时 draw_list 会居中显示 s_status。 */
	const char *waiting = (s_count > 0) ? "加载新一页中" : "加载中";
	busy_frame(waiting);

	/* 【顺序要紧】先停封面,再发接口请求。
	 * 反过来的话,换页时上一页的封面线程会和新的 API 请求并发 ——
	 * 而「图片请求不与 API 请求同时在飞」正是下面放开图片并发的前提。
	 * 这个不变式靠调用顺序保证,比靠一把全局大锁便宜得多。
	 * 放在画帧**之后**:这样那一帧里封面还在,不会先闪掉一排图。 */
	thumb_stop();

	/* 【自动重试】列表接口偶发失败是常态:3DS 的 httpc 本就脆,
	 * B 站对掌机 UA 也时不时风控性地拒一次。这种失败重来一次多半就好了,
	 * 让用户自己按 A 只是把一件机器该做的事推给他。
	 * 但重试必须**可中断**:等待期间照常画帧、B 键随时放弃,
	 * 否则网络真断了就成了一个按不动的三秒卡顿。 */
	int r = -1;
	for (int attempt = 0; ; attempt++) {
		/* 翻页时不提示:列表原样留着,几百毫秒后换成新的一页就是了。
		 * 首次加载没有列表可留,那时才需要一句「加载中」。 */
		r = run_bg(list_fetch_job, NULL, waiting);
		if (r == 0 || attempt >= LIST_RETRY_MAX - 1) break;
		if (s_job_cancelled) break;   /* 用户主动取消:不是错误,别重试 */
		if (net_is_shutting_down() || aptShouldClose()) break;

		/* 退避 0.8s / 1.6s:两次之间不留间隔的话,失败往往只是重复一遍 */
		bool give_up = false;
		char m[96];
		snprintf(m, sizeof(m), "加载失败,重试中 %d/%d(B 放弃)",
		         attempt + 2, LIST_RETRY_MAX);
		u64 t0 = osGetTime();
		u32 wait_ms = 800u * (u32)(attempt + 1);
		while (osGetTime() - t0 < wait_ms) {
			/* 这是我们自己的子循环,一帧扫一次输入 —— 和登录页同一套规矩 */
			hidScanInput();
			if (hidKeysDown() & KEY_B) { give_up = true; break; }
			if (net_is_shutting_down() || aptShouldClose()) { give_up = true; break; }
			busy_frame(m);
		}
		if (give_up) break;
	}

	/* 【接口成功但一条都没有 = 到底了,不是出错】热门只有 22 页左右
	 * (B 站自己的上限),收藏/历史/搜索同理。原来这里照样提交,于是
	 * s_count 变 0:上屏空白、下屏跳「加载失败?按 A 重试」,而接口
	 * 明明是好的 —— 用户按 A 重试多少次都是同一个空页。
	 * 改成留住上一页并把页码退回去:再按一次翻页不会越走越远。 */
	if (r == 0 && s_stage_n == 0 && s_count > 0) {
		/* 退回来源那一页。空页只可能是 R 翻过头翻出来的(L 只会往回走,
		 * 走到的都是有内容的页),所以减一就是用户刚才待着的地方。 */
		if (s_page > 1) s_page--;
		s_page_end = s_page;      /* 记下来,下次 R 直接挡掉 */
		set_status("", "no more pages");
		snprintf(s_busy, sizeof(s_busy), "已经是最后一页");
		if (s_count > 0) thumb_start(s_list, s_count);
		return;
	}
	if (r == 0) {
		memcpy(s_list, s_stage, sizeof(s_list));
		s_count = s_stage_n;
		if (s_mode == MODE_FAV && !s_fav_has_more)
			s_page_end = s_page;
	}
	if (r == 0 || !s_job_cancelled) {
		/* 取消时连滚动位置一起留着 —— 那才叫"当无事发生" */
		s_sel = 0;
		s_scroll = 0.0f;
		s_scroll_t = 0.0f;
	}
	if (r != 0 && s_job_cancelled) {
		/* 取消了就当无事发生:保留原来的列表,状态条清干净 */
		set_status("", "load cancelled");
		s_busy[0] = 0;
	} else if (r != 0) {
		s_count = 0;
		char sbuf[160];
		snprintf(sbuf, sizeof(sbuf), "加载失败 %s(A 重试 / B 返回)",
		         bili_last_error());
		set_status(sbuf, "load failed, A=retry B=back");
		snprintf(s_busy, sizeof(s_busy), "加载失败:%s", bili_last_error());
	} else {
		char buf[64];
		snprintf(buf, sizeof(buf), "loaded page %d, %d items", s_page, s_count);
		set_status("", buf);
		s_busy[0] = 0;      /* 加载成功:清掉上次的失败原因 */
	}
	if (s_count > 0)
		thumb_start(s_list, s_count);
}

static bool s_ptmu_ok = false;

static void fmt_meta(const BiliVideo *v, char *out, size_t n) {
	char views[32] = "";
	if (v->views >= 100000000)
		snprintf(views, sizeof(views), " · %.1f亿播放", v->views / 1e8);
	else if (v->views >= 10000)
		snprintf(views, sizeof(views), " · %.1f万播放", v->views / 1e4);
	else if (v->views >= 0)
		snprintf(views, sizeof(views), " · %ld播放", (long)v->views);
	snprintf(out, n, "%s%s", v->author, views);
}

static void fmt_duration(int sec, char *out, size_t n) {
	if (sec >= 3600)
		snprintf(out, n, "%d:%02d:%02d", sec / 3600, (sec % 3600) / 60, sec % 60);
	else
		snprintf(out, n, "%d:%02d", sec / 60, sec % 60);
}

/* 2 行标题 UTF-8 安全折行缓存(按槽位缓存,避免逐帧重复测宽) */
typedef struct {
	uint32_t hash;
	uint32_t font_gen;
	char line1[128];
	char line2[128];
} TitleWrapCache;
static TitleWrapCache s_twrap[MAX_LIST];

static uint32_t fnv1a_str(const char *s) {
	uint32_t h = 2166136261u;
	while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
	return h;
}

static size_t fit_utf8_prefix(const char *s, float maxw, float scale) {
	size_t len = strlen(s);
	if (len == 0 || ui_text_width(s, scale) <= maxw) return len;
	size_t lo = 0, hi = len;
	char tmp[208];
	while (lo < hi) {
		size_t mid = (lo + hi + 1) / 2;
		while (mid > lo && (((unsigned char)s[mid]) & 0xC0) == 0x80)
			mid--;
		if (mid == lo) break;
		size_t cp = mid < sizeof(tmp) - 1 ? mid : sizeof(tmp) - 1;
		memcpy(tmp, s, cp);
		tmp[cp] = 0;
		if (ui_text_width(tmp, scale) <= maxw) lo = mid;
		else hi = mid - 1;
	}
	return lo;
}

static void get_title_2lines(int idx, const char *title, float maxw,
                             const char **out1, const char **out2) {
	if (idx < 0 || idx >= MAX_LIST || !title) {
		*out1 = ""; *out2 = ""; return;
	}
	TitleWrapCache *c = &s_twrap[idx];
	uint32_t h = fnv1a_str(title);
	uint32_t fg = ui_font_gen();
	if (c->hash != h || c->font_gen != fg) {
		c->hash = h;
		c->font_gen = fg;
		c->line1[0] = 0;
		c->line2[0] = 0;
		size_t p1 = fit_utf8_prefix(title, maxw, UI_SHARP);
		size_t cp1 = p1 < sizeof(c->line1) - 1 ? p1 : sizeof(c->line1) - 1;
		memcpy(c->line1, title, cp1);
		c->line1[cp1] = 0;
		const char *rest = title + p1;
		while (*rest == ' ') rest++;
		if (*rest) {
			if (ui_text_width(rest, UI_SHARP) <= maxw) {
				snprintf(c->line2, sizeof(c->line2), "%s", rest);
			} else {
				float ell_w = ui_text_width("...", UI_SHARP);
				size_t p2 = fit_utf8_prefix(rest, maxw - ell_w, UI_SHARP);
				size_t cp2 = p2 < sizeof(c->line2) - 4 ? p2 : sizeof(c->line2) - 4;
				memcpy(c->line2, rest, cp2);
				c->line2[cp2] = 0;
				strncat(c->line2, "...", sizeof(c->line2) - strlen(c->line2) - 1);
			}
		}
	}
	*out1 = c->line1;
	*out2 = c->line2;
}

/* 上屏顶栏背景:顶部两角直角贴齐 y=0, 底部左右双圆角(r=6px) + 1px 底缘描边 */
static void draw_top_header_bg(float h, float r, float z, u32 fill, u32 border) {
	/* 1px 底部轮廓描边层(下移 1px 露出底边与圆角弧线) */
	C2D_DrawRectSolid(0.0f, 0.0f, z, 400.0f, h - r + 1.0f, border);
	C2D_DrawRectSolid(r, h - r, z, 400.0f - 2.0f * r, r + 1.0f, border);
	C2D_DrawCircleSolid(r, h - r + 1.0f, z, r, border);
	C2D_DrawCircleSolid(400.0f - r, h - r + 1.0f, z, r, border);
	/* 主底色填充层 */
	float zf = z + 0.01f;
	C2D_DrawRectSolid(0.0f, 0.0f, zf, 400.0f, h - r, fill);
	C2D_DrawRectSolid(r, h - r, zf, 400.0f - 2.0f * r, r, fill);
	C2D_DrawCircleSolid(r, h - r, zf, r, fill);
	C2D_DrawCircleSolid(400.0f - r, h - r, zf, r, fill);
}

/* 右侧实时时钟(HH:MM)与 3DS 电池电量图标(每 4 秒节流轮询一次,避免频繁 IPC) */
static void draw_top_clock_battery(float z) {
	static u64 s_poll_t = 0;
	static char s_clk[8] = "--:--";
	static u8 s_bat = 5;
	static u8 s_chg = 0;
	u64 now_ms = osGetTime();
	if (s_poll_t == 0 || now_ms - s_poll_t >= 4000) {
		s_poll_t = now_ms;
		time_t raw = time(NULL);
		struct tm *tmv = localtime(&raw);
		if (tmv) snprintf(s_clk, sizeof(s_clk), "%02d:%02d", tmv->tm_hour, tmv->tm_min);
		if (s_ptmu_ok) {
			u8 lvl = 5, chg = 0;
			if (R_SUCCEEDED(PTMU_GetBatteryLevel(&lvl))) s_bat = lvl > 5 ? 5 : lvl;
			if (R_SUCCEEDED(PTMU_GetBatteryChargeState(&chg))) s_chg = chg;
		}
	}

	/* 电池图标:x=368..392, y=7..19 */
	const float bx = 368.0f, by = 7.0f, bw = 22.0f, bh = 12.0f;
	u32 frame_col = C2D_Color32(0x96, 0x9A, 0xA8, 0xFF);
	u32 bg_col    = C2D_Color32(0x1E, 0x20, 0x2C, 0xFF);
	u32 bar_col   = s_chg ? C2D_Color32(0x47, 0xC9, 0x6B, 0xFF)
	              : (s_bat <= 1 ? C2D_Color32(0xF2, 0x4E, 0x5E, 0xFF)
	                          : C2D_Color32(0xE6, 0xE8, 0xF0, 0xFF));
	C2D_DrawRectSolid(bx, by, z, bw, bh, frame_col);
	C2D_DrawRectSolid(bx + 1.0f, by + 1.0f, z + 0.01f, bw - 2.0f, bh - 2.0f, bg_col);
	C2D_DrawRectSolid(bx + bw, by + 3.0f, z, 2.0f, 6.0f, frame_col);
	for (int g = 0; g < (int)s_bat && g < 5; g++) {
		C2D_DrawRectSolid(bx + 2.5f + g * 3.5f, by + 2.5f, z + 0.02f, 2.5f, 7.0f, bar_col);
	}

	/* 时钟 HH:MM 紧靠电池左侧 */
	float cw = ui_text_width(s_clk, UI_SHARP);
	float th = ui_text_height(UI_SHARP);
	ui_text_z(bx - 6.0f - cw, (26.0f - th) * 0.5f - 1.0f, z + 0.03f, UI_SHARP,
	          C2D_Color32(0xE6, 0xE8, 0xF0, 0xFF), s_clk);
}

static void draw_list(void) {
	ui_begin();
	/* 封面上传预算:静止时每帧 1 张;滚动进行中为 0 */
	{
		float d = s_scroll - s_scroll_t;
		thumb_new_frame((d > -1.0f && d < 1.0f) ? 1 : 0);
	}

	/* 视频列表视口(Scissor y=28..240, 首卡 y=32):防滚动卡片穿模到顶栏且不裁切首卡选中上边框 */
	if (s_count > 0) {
		ui_clip(0.0f, LIST_CLIP_Y, 400.0f, 240.0f - LIST_CLIP_Y);
		int first = (int)(s_scroll / ROW_H);
		if (first < 0) first = 0;
		float th = ui_text_height(UI_SHARP);
		const u32 col_card    = C2D_Color32(0x22, 0x24, 0x30, 0xFF);
		const u32 col_card_hi = C2D_Color32(0x2A, 0x2D, 0x3D, 0xFF);
		const u32 col_border  = C2D_Color32(0x30, 0x33, 0x44, 0xFF);
		const u32 col_title   = C2D_Color32(0xF0, 0xF2, 0xF8, 0xFF);
		const u32 col_meta    = C2D_Color32(0x96, 0x9A, 0xA8, 0xFF);

		for (int i = first; i < s_count; i++) {
			float y = (float)(int)(LIST_Y + i * ROW_H - s_scroll);
			if (y + 62.0f < LIST_CLIP_Y) continue;
			if (y >= 240.0f) break;

			bool sel = (i == s_sel);
			const float cx = 6.0f, cw = 388.0f, ch = 62.0f;
			ui_draw_card(cx, y, cw, ch,
			             sel ? col_card_hi : col_card,
			             sel ? UI_COL_PINK : col_border,
			             0, 0.14f);
			if (sel) {
				/* 选中卡片左侧内部 3px 竖向粉色指示条 */
				ui_draw_round_rect(cx + 2.0f, y + 6.0f, 3.0f, ch - 12.0f,
				                   1.5f, 0.17f, UI_COL_PINK);
			}

			/* 左侧 16:9 封面(96x54, 垂直居中: 4+54+4=62) + 右下角半透明时长角标 */
			const float tx = cx + 8.0f, ty = y + 4.0f;
			const float tw = 96.0f, t_h = 54.0f;
			const C2D_Image *im = thumb_get(i);
			if (im) {
				C2D_DrawImageAt(*im, tx, ty, 0.20f, NULL,
				                tw / (float)THUMB_W, t_h / (float)THUMB_H);
			} else {
				ui_draw_round_rect(tx, ty, tw, t_h, 4.0f, 0.18f,
				                   C2D_Color32(0x30, 0x33, 0x44, 0xFF));
				float dw = ui_text_width("...", UI_SHARP);
				ui_text_z(tx + (tw - dw) * 0.5f, ty + (t_h - th) * 0.5f - 1.0f,
				          0.22f, UI_SHARP, col_meta, "...");
			}
			if (s_list[i].duration > 0) {
				char dur[16];
				fmt_duration(s_list[i].duration, dur, sizeof(dur));
				const float dsc = 0.40f;
				float dw = ui_text_width(dur, dsc);
				float dh = ui_text_height(dsc);
				float bw = dw + 6.0f;
				float bh = dh + 2.0f;
				float bx = tx + tw - bw - 2.0f;
				float by = ty + t_h - bh - 2.0f;
				ui_draw_round_rect(bx, by, bw, bh, 3.0f, 0.30f,
				                   C2D_Color32(0, 0, 0, 185));
				ui_text_z(bx + 3.0f, by + 0.5f, 0.34f, dsc, UI_COL_WHITE, dur);
			}

			/* 右侧文字区:上方最多 2 行自动折行标题 + 底部对齐元信息 */
			const float rx = tx + tw + 8.0f;
			const float rw = (cx + cw) - rx - 6.0f;
			const char *l1 = "", *l2 = "";
			get_title_2lines(i, s_list[i].title, rw, &l1, &l2);
			ui_text_z(rx, y + 4.0f, 0.46f, UI_SHARP, col_title, l1);
			if (l2[0]) {
				ui_text_z(rx, y + 4.0f + th + 1.0f, 0.46f, UI_SHARP, col_title, l2);
			}

			char meta[128];
			fmt_meta(&s_list[i], meta, sizeof(meta));
			ui_text_clipped_z(rx, ty + t_h - th + 1.0f, 0.46f, UI_SHARP, col_meta, meta, rw);
		}
		ui_unclip();
	} else {
		coin3d_update(1.0f / 60.0f);
		coin3d_draw();
		if (s_status[0]) {
			float sw = ui_text_width(s_status, UI_SHARP);
			float sx = 200.0f - sw * 0.5f;
			if (sx < 10.0f) sx = 10.0f;
			ui_text_clipped_z(sx, 204.0f, 0.55f, UI_SHARP, UI_COL_DIM, s_status, 380.0f);
		}
	}

	/* 上屏顶栏(y=0..26):深暗灰蓝 + 底部双圆角(r=6) + 频道胶囊 + 页码 + 时钟/电量 */
	draw_top_header_bg(26.0f, 6.0f, 0.60f,
	                   C2D_Color32(0x1E, 0x20, 0x2C, 0xFF),
	                   C2D_Color32(0x2E, 0x31, 0x42, 0xFF));
	{
		const char *pill_txt = "热门";
		char extra_txt[96] = "";
		switch (s_mode) {
		case MODE_SEARCH:
			pill_txt = "搜索";
			snprintf(extra_txt, sizeof(extra_txt), "P%d · %s", s_page, s_keyword);
			break;
		case MODE_RECOMMEND:
			pill_txt = "推荐";
			snprintf(extra_txt, sizeof(extra_txt), "P%d", s_page);
			break;
		case MODE_HISTORY:
			pill_txt = "历史记录";
			snprintf(extra_txt, sizeof(extra_txt), "P%d", s_page);
			break;
		case MODE_FAV:
			pill_txt = "收藏";
			if (s_fav_title[0])
				snprintf(extra_txt, sizeof(extra_txt), "P%d · %s", s_page, s_fav_title);
			else
				snprintf(extra_txt, sizeof(extra_txt), "P%d", s_page);
			break;
		case MODE_TOVIEW:
			pill_txt = "稍后再看";
			snprintf(extra_txt, sizeof(extra_txt), "P%d", s_page);
			break;
		default:
			pill_txt = "热门";
			snprintf(extra_txt, sizeof(extra_txt), "P%d", s_page);
			break;
		}
		float pw = ui_text_width(pill_txt, UI_SHARP) + 14.0f;
		float th = ui_text_height(UI_SHARP);
		if (pw < 38.0f) pw = 38.0f;
		if (pw > 110.0f) pw = 110.0f;
		ui_draw_round_rect(8.0f, 4.0f, pw, 18.0f, 5.0f, 0.64f, UI_COL_PINK);
		float ptw = ui_text_width(pill_txt, UI_SHARP);
		ui_text_z(8.0f + (pw - ptw) * 0.5f, 4.0f + (18.0f - th) * 0.5f - 1.0f,
		          0.68f, UI_SHARP, UI_COL_WHITE, pill_txt);
		float ex = 8.0f + pw + 8.0f;
		float emax = 312.0f - ex;
		if (emax > 20.0f && extra_txt[0]) {
			ui_text_clipped_z(ex, (26.0f - th) * 0.5f - 1.0f, 0.68f, UI_SHARP,
			                  C2D_Color32(0x96, 0x9A, 0xA8, 0xFF), extra_txt, emax);
		}
	}
	draw_top_clock_battery(0.66f);
}

typedef struct {
	bool refresh, settings, hist, fav, popular, recommend, toview, login, relay;
} ListActions;

static void draw_menu_card(float x, float y, float w, float h, int spr,
                           const char *label, bool active, bool focused,
                           bool touched, float tx, float ty, bool *out_hit) {
	if (active) {
		/* 当前所在频道(Active):粉色实心圆角填充 */
		ui_draw_card(x, y, w, h, UI_COL_ACCENT, 0, 0, 0.40f);
	} else if (focused) {
		/* 方向键预选目标(Focused != Active):2px 亮粉色圆角描边 + 微亮卡片底色 */
		ui_draw_round_rect(x - 2.0f, y - 2.0f, w + 4.0f, h + 4.0f,
		                   UI_CARD_RADIUS + 2.0f, 0.40f, UI_COL_PINK);
		ui_draw_round_rect(x, y, w, h, UI_CARD_RADIUS, 0.41f, UI_COL_CARD_ACTIVE);
	} else {
		ui_draw_card(x, y, w, h, UI_COL_CARD, UI_COL_BORDER, 0, 0.40f);
	}
	float lw = ui_text_width(label, UI_SHARP);
	float th = ui_text_height(UI_SHARP);
	float total_w = 16.0f + 6.0f + lw;
	float sx = (float)(int)(x + (w - total_w) * 0.5f + 0.5f);
	/* 传入 tint=0 保持原图纯白前景与透明镂空 */
	ui_draw_sprite(spr, sx, y + (h - 16.0f) * 0.5f, 0.52f, 0, 1.0f, 1.0f);
	ui_text_z(sx + 16.0f + 6.0f, y + (h - th) * 0.5f - 1.0f, 0.55f, UI_SHARP,
	          (active || focused) ? UI_COL_WHITE : UI_COL_TEXT, label);
	if (touched && tx >= x && tx < x + w && ty >= y && ty < y + h)
		*out_hit = true;
}

static void draw_bottom_list(bool touched, float tx, float ty, ListActions *act) {
	ui_begin_bottom();

	/* 顶栏(y=0..30):深色底条 + 1px 底部分隔线 + 小电视 + 登录态 + [刷新]按钮 */
	ui_rect_z(0.0f, 0.0f, 0.35f, 320.0f, 30.0f, C2D_Color32(0x1D, 0x1D, 0x28, 0xFF));
	ui_rect_z(0.0f, 29.0f, 0.36f, 320.0f, 1.0f, C2D_Color32(0x2B, 0x2B, 0x3A, 0xFF));

	ui_draw_sprite(UI_SPR_TOP_TV, 10.0f, 6.0f, 0.50f, 0, 1.0f, 1.0f);
	if (!net_has_relay()) {
		ui_text_clipped(35.0f, 8.0f, UI_SHARP, UI_COL_ACCENT,
		                "未配置中转服务器（点击设置）", 214.0f);
		if (touched && tx >= 8.0f && tx < 250.0f && ty >= 0.0f && ty < 30.0f)
			act->relay = true;
	} else {
		char login_buf[96];
		const char *uname = bili_username();
		if (bili_logged_in())
			snprintf(login_buf, sizeof(login_buf), "已登录: %s", uname ? uname : "中转就绪");
		else
			snprintf(login_buf, sizeof(login_buf), "未登录(点此扫码)");
		ui_text_clipped(35.0f, 8.0f, UI_SHARP,
		                bili_logged_in() ? UI_COL_TEXT : UI_COL_ACCENT,
		                login_buf, 214.0f);
		if (touched && tx >= 8.0f && tx < 250.0f && ty >= 0.0f && ty < 30.0f)
			act->login = true;
	}

	ui_draw_card(254.0f, 5.0f, 56.0f, 20.0f, UI_COL_CARD, UI_COL_BORDER, 0, 0.40f);
	{
		float rw = ui_text_width("刷新", UI_SHARP);
		float th = ui_text_height(UI_SHARP);
		float tot = 14.0f + 4.0f + rw;
		float rx = 254.0f + (56.0f - tot) * 0.5f;
		ui_draw_sprite(UI_SPR_REFRESH, rx, 5.0f + (20.0f - 14.0f) * 0.5f,
		               0.52f, 0, 14.0f / 16.0f, 14.0f / 16.0f);
		ui_text_z(rx + 14.0f + 4.0f, 5.0f + (20.0f - th) * 0.5f - 1.0f,
		          0.55f, UI_SHARP, UI_COL_TEXT, "刷新");
	}
	if (touched && tx >= 254.0f && tx < 310.0f && ty >= 3.0f && ty < 27.0f)
		act->refresh = true;

	/* 中部 2x3 暗色圆角网格卡片:区分当前频道(active)与方向键预选光标(focused) */
	MenuCardId active_card = s_menu_order[s_menu_active];
	MenuCardId focus_card  = s_menu_order[s_menu_focus];
	bool hit = false;

	draw_menu_card(10.0f, 38.0f, 145.0f, 44.0f, UI_SPR_CAT_RCMD, "推荐",
	               active_card == MENU_CARD_RCMD, focus_card == MENU_CARD_RCMD,
	               touched, tx, ty, &hit);
	if (hit) { act->recommend = true; s_menu_focus = MENU_CARD_RCMD; hit = false; }

	draw_menu_card(165.0f, 38.0f, 145.0f, 44.0f, UI_SPR_CAT_HOT, "热门",
	               active_card == MENU_CARD_HOT, focus_card == MENU_CARD_HOT,
	               touched, tx, ty, &hit);
	if (hit) { act->popular = true; s_menu_focus = MENU_CARD_HOT; hit = false; }

	draw_menu_card(10.0f, 88.0f, 145.0f, 44.0f, UI_SPR_CAT_HIST, "历史",
	               active_card == MENU_CARD_HIST, focus_card == MENU_CARD_HIST,
	               touched, tx, ty, &hit);
	if (hit) { act->hist = true; s_menu_focus = MENU_CARD_HIST; hit = false; }

	draw_menu_card(165.0f, 88.0f, 145.0f, 44.0f, UI_SPR_CAT_FAV,
	               s_mode == MODE_FAV ? "切换收藏夹" : "收藏",
	               active_card == MENU_CARD_FAV, focus_card == MENU_CARD_FAV,
	               touched, tx, ty, &hit);
	if (hit) { act->fav = true; s_menu_focus = MENU_CARD_FAV; hit = false; }

	draw_menu_card(10.0f, 138.0f, 145.0f, 44.0f, UI_SPR_CAT_SET, "设置",
	               active_card == MENU_CARD_SET, focus_card == MENU_CARD_SET,
	               touched, tx, ty, &hit);
	if (hit) { act->settings = true; s_menu_focus = MENU_CARD_SET; hit = false; }

	draw_menu_card(165.0f, 138.0f, 145.0f, 44.0f, UI_SPR_CAT_LATER, "稍后再看",
	               active_card == MENU_CARD_LATER, focus_card == MENU_CARD_LATER,
	               touched, tx, ty, &hit);
	if (hit) { act->toview = true; s_menu_focus = MENU_CARD_LATER; hit = false; }

	/* 状态提示行(y=188, 与上方卡片及下方按键栏均保留清晰间距) */
	{
		int done = 0, total = 0;
		bool busy = thumb_progress(&done, &total);
		if (s_busy[0]) {
			ui_text_clipped(10.0f, 188.0f, UI_SHARP, UI_COL_ACCENT, s_busy, 300.0f);
		} else if (busy && total > 0) {
			char pbuf[48];
			snprintf(pbuf, sizeof(pbuf), "加载封面 %d/%d", done, total);
			ui_text(10.0f, 188.0f, UI_SHARP, UI_COL_DIM, pbuf);
		} else if (s_count == 0) {
			ui_text(10.0f, 188.0f, UI_SHARP, UI_COL_ACCENT, "等待加载 (按 A 重试)");
		}
	}

	/* 底部老 3DS 操作提示栏(y=215, 5 组图标复用公共 ui_draw_key_hints) */
	{
		static const UiKeyHint hints[5] = {
			{ UI_SPR_KEY_A,    15.0f, "播放",     false },
			{ UI_SPR_KEY_Y,    15.0f, "搜索",     false },
			{ UI_SPR_KEY_LR,   34.0f, "翻页",     false },
			{ UI_SPR_KEY_DPAD, 15.0f, "选择频道", false },
			{ UI_SPR_KEY_X,    15.0f, "确认",     false },
		};
		ui_draw_key_hints(hints, 5, 215.0f, 0.55f);
	}
}

/* ---------- 设置页 ----------
 * 下屏是可滚动列表,上屏是「你刚碰的那一项」的说明。
 * 双屏机器上「下屏操作、上屏解释」是最自然的分工 —— 像「解码方式」
 * 「画面比例」这类一句话说不清的选项,以前只能靠用户点了看效果去猜。
 *
 * 说明文字要**预先折好行**:上屏可用宽度 384px,汉字在清晰档约 18px 一个,
 * 一行放得下 20 个左右。自动折行要按字宽逐字量,而这些文字是写死的,
 * 写的时候折一次比每帧算一次划算。 */

static char s_disc_url[256] = "";
static int discover_relay_job(void *u) {
	(void)u;
	return net_discover_relay(s_disc_url, sizeof(s_disc_url));
}

static bool edit_relay_url_via_ime(void) {
	BiliRelayConfig cfg;
	relay_config_load(&cfg);
	if (relay_config_edit_url_swkbd(&cfg)) {
		snprintf(s_busy, sizeof(s_busy), "已保存中转地址: %s", net_relay_url());
		return true;
	}
	return false;
}

static void open_relay_menu(void) {
	char msg[160] = "";
	bool msg_err = false;
	char prev_url[256];
	snprintf(prev_url, sizeof(prev_url), "%s", net_relay_url());

	while (aptMainLoop()) {
		hidScanInput();
		u32 kd = hidKeysDown();
		touchPosition tp = { 0, 0 };
		bool touched = (kd & KEY_TOUCH) != 0;
		if (touched) hidTouchRead(&tp);
		if ((kd & KEY_B) || net_is_shutting_down() || aptShouldClose())
			break;

		coin3d_update(1.0f / 60.0f);
		ui_begin();
		coin3d_draw();
		ui_rect_z(0, 0, 0.6f, 400, 26, UI_COL_HEADER);
		ui_rect_z(0, 25, 0.61f, 400, 1, UI_COL_ACCENT);
		ui_text_z(12, 3, 0.7f, UI_SHARP, UI_COL_ACCENT, "中转服务器地址设置");
		ui_text_z(20, 206, 0.7f, UI_SHARP, UI_COL_DIM,
		          "在下屏选择配置方式，保存后自动生效。");

		ui_begin_bottom();
		/* 当前地址卡片 */
		ui_draw_card(10.0f, 8.0f, 300.0f, 44.0f, UI_COL_CARD, UI_COL_BORDER, 0, 0.40f);
		ui_text(18.0f, 12.0f, UI_SHARP, UI_COL_DIM, "当前中转地址:");
		if (net_has_relay())
			ui_text_clipped(18.0f, 30.0f, UI_SHARP, UI_COL_TEXT, net_relay_url(), 284.0f);
		else
			ui_text(18.0f, 30.0f, UI_SHARP, UI_COL_ACCENT, "未配置（点击下方选项设置）");

		/* 三个操作卡片 */
		ui_theme_draw_card(10.0f, 60.0f, 300.0f, 38.0f, 0.40f, true);
		bool hit_ime = ui_button(10.0f, 60.0f, 300.0f, 38.0f, "[A] 手动输入地址",
		                         0, touched, tp.px, tp.py);

		ui_theme_draw_card(10.0f, 104.0f, 300.0f, 38.0f, 0.40f, false);
		bool hit_disc = ui_button(10.0f, 104.0f, 300.0f, 38.0f, "[X] 局域网自动搜索",
		                          0, touched, tp.px, tp.py);

		ui_theme_draw_card(10.0f, 148.0f, 300.0f, 38.0f, 0.40f, false);
		bool hit_docs = ui_button(10.0f, 148.0f, 300.0f, 38.0f, "[Y] 打开三步配置引导",
		                          0, touched, tp.px, tp.py);

		if (msg[0]) {
			ui_text_clipped(10.0f, 192.0f, UI_SHARP,
			                msg_err ? UI_COL_ACCENT : UI_COL_BLUE, msg, 300.0f);
		}
		ui_text(10.0f, 214.0f, UI_SHARP, UI_COL_DIM, "[A] 输入  [X] 搜局域网  [Y] 引导  [B] 返回");
		ui_end();

		if (hit_ime || (kd & KEY_A)) {
			if (edit_relay_url_via_ime()) {
				snprintf(msg, sizeof(msg), "已保存: %s", net_relay_url());
				msg_err = false;
			}
		} else if (hit_disc || (kd & KEY_X)) {
			s_disc_url[0] = 0;
			int r = run_bg(discover_relay_job, NULL, "正在搜索局域网服务端");
			if (r == 0 && s_disc_url[0]) {
				char norm[256] = "";
				net_set_relay_url(s_disc_url, norm, sizeof(norm));
				snprintf(msg, sizeof(msg), "发现服务端: %s", norm);
				msg_err = false;
			} else {
				snprintf(msg, sizeof(msg),
				         "未发现局域网服务端，请确认已在电脑/手机启动或手动输入");
				msg_err = true;
			}
		} else if (hit_docs || (kd & KEY_Y)) {
			docs_run();
		}
	}

	if (net_has_relay() && strcmp(prev_url, net_relay_url()) != 0) {
		bili_init();
		s_page = 1;
		load_list();
	}
}

static void run_boot_splash(u64 duration_ms) {
	u64 t0 = osGetTime();
	while (aptMainLoop()) {
		if (net_is_shutting_down() || aptShouldClose()) break;
		hidScanInput();
		u32 kd = hidKeysDown();
		if (kd & (KEY_A | KEY_B | KEY_START | KEY_TOUCH)) break;
		if (osGetTime() - t0 >= duration_ms) break;

		coin3d_update(1.0f / 60.0f);
		ui_begin();
		coin3d_draw();
		ui_text_z(164.0f, 206.0f, 0.7f, UI_SHARP, UI_COL_ACCENT, "BiliCTR");

		ui_begin_bottom();
		ui_theme_draw_card(20.0f, 64.0f, 280.0f, 112.0f, 0.40f, true);
		ui_draw_sprite(UI_SPR_TOP_TV, 146.0f, 77.0f, 0.55f, 0, 1.0f, 1.0f);
		{
			const char *t1 = "BiliCTR " APP_VERSION;
			float w1 = ui_text_width(t1, UI_SHARP);
			ui_text_z(160.0f - w1 * 0.5f, 106.0f, 0.55f, UI_SHARP, UI_COL_TEXT, t1);
			const char *t2 = "Old 3DS Cloud-Relay Bilibili Client";
			float w2 = ui_text_width(t2, UI_SHARP);
			ui_text_z(160.0f - w2 * 0.5f, 130.0f, 0.55f, UI_SHARP, UI_COL_DIM, t2);
			const char *t3 = "按 A / B / 触屏跳过开屏动画";
			float w3 = ui_text_width(t3, UI_SHARP);
			ui_text_z(160.0f - w3 * 0.5f, 152.0f, 0.55f, UI_SHARP, UI_COL_BLUE, t3);
		}
		ui_end();
	}
}

static void show_relay_guide_modal(bool is_playback_block) {
	char modal_msg[128] = "";
	while (aptMainLoop()) {
		hidScanInput();
		u32 kd = hidKeysDown();
		touchPosition tp = { 0, 0 };
		bool touched = (kd & KEY_TOUCH) != 0;
		if (touched) hidTouchRead(&tp);
		if (net_is_shutting_down() || aptShouldClose())
			break;

		coin3d_update(1.0f / 60.0f);
		ui_begin();
		coin3d_draw();
		ui_rect_z(0, 0, 0.6f, 400, 26, UI_COL_HEADER);
		ui_rect_z(0, 25, 0.61f, 400, 1, UI_COL_ACCENT);
		ui_text_z(12, 3, 0.7f, UI_SHARP, UI_COL_ACCENT,
		          is_playback_block ? "未配置中转服务器" : "欢迎使用 BiliCTR · 首次引导");
		ui_text_z(20, 206, 0.7f, UI_SHARP, UI_COL_DIM,
		          "请在下方选择：局域网搜索、手动输入或查看三步配置引导。");

		ui_begin_bottom();
		/* 模态引导卡片 */
		ui_rect_z(0.0f, 0.0f, 0.35f, BOT_SCREEN_W, BOT_SCREEN_H, UI_COL_OVERLAY);
		ui_theme_draw_card(12.0f, 10.0f, 296.0f, 220.0f, 0.40f, true);
		ui_text_z(24.0f, 18.0f, 0.55f, UI_SHARP, UI_COL_ACCENT,
		          is_playback_block ? "未配置中转服务器，无法播放" : "欢迎使用 BiliCTR · 首次配置");
		if (modal_msg[0]) {
			ui_text_clipped_z(24.0f, 38.0f, 0.55f, UI_SHARP, UI_COL_BLUE, modal_msg, 272.0f);
		} else {
			ui_text_clipped_z(24.0f, 38.0f, 0.55f, UI_SHARP, UI_COL_DIM,
			                  "配置将自动保存至 sdmc:/3ds/BiliCTR/config.ini", 272.0f);
		}

		ui_theme_draw_card(24.0f, 62.0f, 272.0f, 34.0f, 0.45f, false);
		bool hit_x = ui_button(24.0f, 62.0f, 272.0f, 34.0f,
		                       "[X] 局域网自动搜索", 0, touched, tp.px, tp.py);

		ui_theme_draw_card(24.0f, 102.0f, 272.0f, 34.0f, 0.45f, true);
		bool hit_a = ui_button(24.0f, 102.0f, 272.0f, 34.0f,
		                       "[A] 手动输入中转地址", 0, touched, tp.px, tp.py);

		ui_theme_draw_card(24.0f, 142.0f, 272.0f, 34.0f, 0.45f, false);
		bool hit_y = ui_button(24.0f, 142.0f, 272.0f, 34.0f,
		                       "[Y] 打开三步配置引导", 0, touched, tp.px, tp.py);

		ui_theme_draw_card(24.0f, 182.0f, 272.0f, 32.0f, 0.45f, false);
		bool hit_b = ui_button(24.0f, 182.0f, 272.0f, 32.0f,
		                       is_playback_block ? "[B] 返回" : "[B] 稍后再说",
		                       0, touched, tp.px, tp.py);
		ui_end();

		if (hit_x || (kd & KEY_X)) {
			s_disc_url[0] = 0;
			int r = run_bg(discover_relay_job, NULL, "正在搜索局域网服务端");
			if (r == 0 && s_disc_url[0]) {
				char norm[256] = "";
				net_set_relay_url(s_disc_url, norm, sizeof(norm));
				bili_init();
				s_page = 1;
				load_list();
				break;
			} else {
				snprintf(modal_msg, sizeof(modal_msg), "未探测到服务端，请按 A 手动输入");
			}
		} else if (hit_a || (kd & KEY_A)) {
			if (edit_relay_url_via_ime() && net_has_relay()) {
				bili_init();
				s_page = 1;
				load_list();
				break;
			}
		} else if (hit_y || (kd & KEY_Y)) {
			docs_run();
			if (net_has_relay()) {
				bili_init();
				s_page = 1;
				load_list();
				break;
			}
		} else if (hit_b || (kd & KEY_B)) {
			break;
		}
	}
}

enum { SET_RELAY, SET_DANMAKU, SET_QN, SET_DECODE, SET_CACHE, SET_LOGIN, SET_DEBUG, SET_BACK, SET_N };

static void settings_rows(UiRow *r, char *cachebuf, size_t cbn) {
	if (thumb_cache_clearing())
		/* 带上百分比:光一句「清理中…」分不出是在干活还是卡住了,
		 * 而缓存里几千个文件时它本来就要转好一会儿 */
		snprintf(cachebuf, cbn, "清理中 %d%%", thumb_cache_clear_pct());
	else
		snprintf(cachebuf, cbn, "清理 %dMB", (int)(thumb_cache_kb() / 1024));
	r[SET_RELAY]   = (UiRow){ "中转服务器地址",
		net_has_relay() ? net_relay_url() : "未配置（点击设置）",
		"配置中转服务器地址。\n支持手动输入、局域网自动\n搜索，或查看三端配置文档。" };
	r[SET_DANMAKU] = (UiRow){ "弹幕", g_danmaku ? "开" : "关",
		"是否加载并显示弹幕。\n关掉可以省下加载时间和\n绘制开销。" };
	r[SET_QN]      = (UiRow){ "分辨率", "老3DS固定 (360P)",
		"老 3DS 固定锁定 360P (qn=16)。\n"
		"避免切换高分辨率导致软解卡顿\n或内存溢出,不可修改。", true };
	r[SET_DECODE]  = (UiRow){ "解码方式", g_force_sw ? "强制软解" : "自动",
		"自动 = 有硬件解码器就用它,\n失败自动退回软件解码。\n"
		"软解 = 一律用 CPU 解码,\n兼容性最好,但慢很多。\n\n"
		"通常保持「自动」即可。" };
	r[SET_CACHE]   = (UiRow){ "封面缓存", cachebuf,
		"列表封面存在 SD 卡上,\n下次遇到同一个视频就不用\n重新下载。\n"
		"点一下清空;超过 100MB\n也会自动清。" };
	r[SET_LOGIN]   = (UiRow){ "扫码登录", bili_logged_in() ? "已登录" : "未登录",
		"用手机 B 站 App 扫码登录。\n登录成功后凭据自动同步到\n中转服务端,无需手动导出。" };
	r[SET_DEBUG]   = (UiRow){ "调试台", NULL,
		"切到全屏日志页。\n记录最近 400 行:网络请求、\n解码状态、错误码。\n"
		"出问题时把它拍下来,\n比任何文字描述都有用。\n手指拖动滚动,双击退出。" };
	r[SET_BACK]    = (UiRow){ "返回", NULL, "回到视频列表。\nB 键同样可以。" };
}

static void draw_settings(bool touched, bool holding, bool released,
                          float tx, float ty) {
	UiRow rows[SET_N];
	char cachebuf[32];
	settings_rows(rows, cachebuf, sizeof(cachebuf));

	/* 上屏:说明。没选中任何一项时给一段总览,别留空屏 */
	int f = ui_list_focus();
	const char *ttl = (f >= 0 && f < SET_N) ? rows[f].name : "设置";
	const char *body = (f >= 0 && f < SET_N) ? rows[f].help
	                 : "下屏点按修改。\n碰哪一项,这里就说明哪一项。";
	char brand[48];
	snprintf(brand, sizeof(brand), "BiliCTR v%s   Old 3DS 云端中转客户端",
	         APP_VERSION);
	ui_help_draw(ttl, body, "仅供学习交流  严禁用于商业用途", brand);

	if (ui_console_active()) return;   /* 调试台占着下屏 */
	int hit = ui_list_draw("设置", rows, SET_N, touched, holding, released, tx, ty);
	switch (hit) {
	case SET_RELAY:
		s_want_relay_menu = true;
		break;
	case SET_DANMAKU:
		g_danmaku = !g_danmaku;
		settings_set("danmaku", g_danmaku);
		break;
	case SET_QN:
		/* 老 3DS 固定只读展示项,禁止切换 */
		break;
	case SET_DECODE:
		g_force_sw = !g_force_sw;
		settings_set("force_sw", g_force_sw);
		break;
	case SET_CACHE:
		/* 【异步】目录里可能有几万个文件,同步删会把界面冻住 */
		thumb_cache_clear_async();
		break;
	case SET_LOGIN:
		s_in_settings = false;
		s_want_login = true;
		break;
	case SET_DEBUG:
		/* 帧结束后再切:当帧内切会被 GPU 覆盖成花屏 */
		s_debug_ui = true;
		break;
	case SET_BACK:
		s_in_settings = false;
		break;
	default: break;
	}
}

/* 阻塞网络操作前调用:立即画一帧,把"正在做什么"刷到状态条上 */
/* 【换 P 时别退回列表页】置位后 busy_frame 只画一句提示,不画视频列表。
 * 在播放中换 P,视觉上应该是「同一部片子换一集」,而闪回一整屏列表
 * 会让人以为已经退出播放了 —— 何况一两秒后又跳回播放器,更乱。 */
static bool s_busy_minimal = false;

static int fav_folders_job(void *unused) {
	(void)unused;
	return bili_fav_folders(s_fav_folders, MAX_FAV_FOLDERS, &s_fav_nfolders);
}

static void enter_fav_picker(void) {
	s_busy_minimal = false;
	busy_frame("加载收藏夹中");
	thumb_stop();
	int r = run_bg(fav_folders_job, NULL, "加载收藏夹中");
	if (r != 0 && s_job_cancelled) {
		set_status("", "fav folders cancelled");
		s_busy[0] = 0;
		sync_menu_active_and_focus();
		if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
		return;
	}
	if (r != 0 || s_fav_nfolders <= 0) {
		snprintf(s_busy, sizeof(s_busy),
		         r != 0 ? "收藏夹加载失败:%s" : "暂无可用收藏夹",
		         bili_last_error());
		sync_menu_active_and_focus();
		if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
		return;
	}
	s_busy[0] = 0;
	s_fav_pick_sel = 0;
	for (int i = 0; i < s_fav_nfolders; i++) {
		if (s_fav_folders[i].id == s_fav_media_id) {
			s_fav_pick_sel = i;
			break;
		}
	}
	s_in_fav_pick = true;
	ui_list_reset();
	ui_list_set_focus(s_fav_pick_sel, s_fav_nfolders);
	if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
}

static int draw_fav_picker(bool touched, bool holding, bool released,
                           float tx, float ty) {
	UiRow rows[MAX_FAV_FOLDERS];
	char cntbuf[MAX_FAV_FOLDERS][24];
	for (int i = 0; i < s_fav_nfolders; i++) {
		snprintf(cntbuf[i], sizeof(cntbuf[i]), "%d个视频", s_fav_folders[i].count);
		rows[i] = (UiRow){ s_fav_folders[i].title, cntbuf[i], NULL };
	}
	draw_list();
	if (ui_console_active()) return -1;
	return ui_list_draw("选择收藏夹", rows, s_fav_nfolders,
	                    touched, holding, released, tx, ty);
}

static void do_search(void) {
	char input[128] = {0};
	/* 自带触屏拼音输入法(词库 romfs:/pinyin.dic);
	 * 词库缺失时退化为英文键盘,不再依赖 3DS 系统键盘 */
	if (ime_input("搜索视频", s_keyword, input, sizeof(input)) && input[0]) {
		snprintf(s_keyword, sizeof(s_keyword), "%s", input);
		s_mode = MODE_SEARCH;
		s_page = 1;
		load_list();
	}
}



/* ---------- 把阻塞的网络调用挪出主线程 ----------
 * 取列表、查分P、解析播放地址都是同步 HTTP,实测每次 0.8~1.1 秒。
 * 直接在主线程上调,那一秒界面完全冻住 —— 连"正在做什么"的动画都不动,
 * 和死机没法区分(这正是被反复反馈的"卡住")。
 *
 * 做法不是把整套流程改成异步(那要重写调用链),而是**把这一次调用
 * 放到临时线程上,主线程原地转着画帧**。逻辑顺序完全不变,
 * 调用方拿到的还是同一个返回值,只是期间界面活着。 */
typedef struct {
	int (*fn)(void *);
	void *arg;
	volatile int done;
	int ret;
} AsyncJob;

static void async_job_thread(void *p) {
	AsyncJob *j = (AsyncJob *)p;
	j->ret = j->fn(j->arg);
	__dmb();
	j->done = 1;
}

/* 返回 fn 的返回值。建不出线程就退回同步调用 —— 慢一点也比不能用强。 */
/* 上一次 run_bg 是不是被用户按 B 掐掉的。调用方据此决定「失败」要不要
 * 报错、要不要重试 —— 主动取消不是错误,不该弹「加载失败」也不该自动重来。 */
static int run_bg(int (*fn)(void *), void *arg, const char *msg) {
	AsyncJob job = { fn, arg, 0, -1 };
	/* 优先级比主线程低一档:它只是在等网络,不该和界面抢 */
	Thread th = NULL;
	static const int cores[] = { 2, 3, -2 };
	for (int i = 0; i < 3 && !th; i++)
		th = threadCreate(async_job_thread, &job, 16 * 1024, 0x31, cores[i], false);
	if (!th) return fn(arg);
	static const char *dots[4] = { "", ".", "..", "..." };
	bool cancelling = false;
	s_job_cancelled = false;
	while (!job.done && aptMainLoop()) {
		hidScanInput();
		/* 【B 取消】httpc 的请求既没有超时也不看标志位,唯一能中断它的
		 * 办法是从外面把连接掐掉 —— net_cancel_streams 就是干这个的
		 * (挂起和退出路径本来就在用它,是条验证过的路)。
		 * 掐完那个阻塞调用会很快带着错误返回,于是这个循环自然结束。 */
		if (!cancelling && (hidKeysDown() & KEY_B)) {
			cancelling = true;
			s_job_cancelled = true;
			net_cancel_streams();
		}
		char m[96];
		/* 不换成「正在取消」:掐掉连接后阻塞调用几十毫秒内就带错误返回了,
		 * 为这一瞬间换一句话,看着反倒像又开始干别的活。只收起 B 的提示 */
		if (msg[0]) snprintf(m, sizeof(m), "%s%s%s",
		                     msg, dots[(osGetTime() / 300) % 4],
		                     cancelling ? "" : "   (B 取消)");
		else m[0] = 0;      /* 空消息 = 界面照常,状态条不占用 */
		busy_frame(m);
		if (net_is_shutting_down() || aptShouldClose()) break;
	}
	thread_reap(&th, 10000000000ULL, "bg job");
	return job.done ? job.ret : -1;
}

static void busy_frame(const char *msg) {
	snprintf(s_busy, sizeof(s_busy), "%s", msg);
	if (s_busy_minimal) {
		/* 两屏都要画:少画一屏的话,GPU 的两个后台缓冲各留着一份旧内容,
		 * 表现就是闪烁(这个坑在选集页和调试台那里已经踩过) */
		ui_begin();
		float tw = ui_text_width(msg, UI_SHARP);
		ui_text(200.0f - tw / 2.0f, 112, UI_SHARP, UI_COL_TEXT, msg);
		if (!ui_console_active()) {
			ui_begin_bottom();
			ui_text_clipped(10, 110, UI_SHARP, UI_COL_DIM, msg, 300);
		}
		ui_end();
		return;
	}
	draw_list();
	if (!ui_console_active()) {
		ListActions dummy = { 0 };
		draw_bottom_list(false, 0, 0, &dummy);
	}
	ui_end();
}


static char s_qr_url[512];
static char s_qr_key[64];
static int  s_qr_code;

static int qr_gen_job(void *u) {
	(void)u;
	return bili_qr_generate(s_qr_url, sizeof(s_qr_url), s_qr_key, sizeof(s_qr_key));
}
static int qr_poll_job(void *u) {
	(void)u;
	return bili_qr_poll(s_qr_key, &s_qr_code);
}

static void do_login(void) {
	thumb_stop();
	s_busy_minimal = false;
	if (run_bg(qr_gen_job, NULL, "获取二维码中") != 0) {
		if (!s_job_cancelled)
			snprintf(s_busy, sizeof(s_busy), "获取二维码失败:%s", bili_last_error());
		if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
		return;
	}
	uint8_t qr[qrcodegen_BUFFER_LEN_MAX];
	uint8_t tmp[qrcodegen_BUFFER_LEN_MAX];
	if (!qrcodegen_encodeText(s_qr_url, tmp, qr, qrcodegen_Ecc_MEDIUM,
	                          1, 10, qrcodegen_Mask_AUTO, true)) {
		snprintf(s_busy, sizeof(s_busy), "二维码生成失败");
		if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
		return;
	}
	s_busy[0] = 0;

	const char *msg = "请使用手机 B 站客户端扫描二维码";
	bool expired = false;
	u64 last_poll = 0;
	AsyncJob pjob = { qr_poll_job, NULL, 0, -1 };
	Thread pth = NULL;

	while (aptMainLoop()) {
		hidScanInput();
		u32 kd = hidKeysDown();
		if ((kd & KEY_B) || net_is_shutting_down() || aptShouldClose()) {
			if (pth) {
				net_cancel_streams();
				thread_reap(&pth, 5000000000ULL, "qr poll");
			}
			set_status("已取消登录", "login cancelled");
			break;
		}
		if (expired && (kd & KEY_X) && !pth) {
			if (run_bg(qr_gen_job, NULL, "刷新二维码中") == 0 &&
			    qrcodegen_encodeText(s_qr_url, tmp, qr, qrcodegen_Ecc_MEDIUM,
			                         1, 10, qrcodegen_Mask_AUTO, true)) {
				expired = false;
				msg = "请使用手机 B 站客户端扫描二维码";
				last_poll = osGetTime();
			} else {
				msg = "二维码刷新失败，按 X 重试或 B 退出";
			}
		}

		/* 收割已完成的轮询线程 */
		if (pth && pjob.done) {
			thread_reap(&pth, 5000000000ULL, "qr poll");
			if (pjob.ret == 0) {
				if (s_qr_code == 0) {
					snprintf(s_busy, sizeof(s_busy), "登录成功，已同步至服务端");
					set_status("登录成功，已同步至服务端", "login OK (synced)");
					if (s_mode == MODE_FAV) {
						enter_fav_picker();
					} else if (s_count > 0 && !net_is_shutting_down()) {
						thumb_start(s_list, s_count);
					}
					return;
				} else if (s_qr_code == 86090) {
					msg = "已扫码，请在手机上确认登录";
				} else if (s_qr_code == 86038) {
					expired = true;
					msg = "二维码已过期，按 X 键刷新";
				} else if (s_qr_code == 86101) {
					msg = "请使用手机 B 站客户端扫描二维码";
				}
			}
		}

		/* 每 2 秒异步轮询一次扫码状态 */
		u64 now = osGetTime();
		if (!expired && !pth && now - last_poll >= 2000) {
			last_poll = now;
			pjob.done = 0;
			pjob.ret = -1;
			static const int cores[] = { 2, 3, -2 };
			for (int i = 0; i < 3 && !pth; i++)
				pth = threadCreate(async_job_thread, &pjob, 16 * 1024, 0x31, cores[i], false);
		}

		ui_begin();
		ui_text(112, 6, UI_SHARP, UI_COL_TEXT, "手机 B 站 App 扫码登录");
		ui_qr(qr, 200, 114, 4);
		float mw = ui_text_width(msg, UI_SHARP);
		ui_text(200.0f - mw / 2.0f, 206, UI_SHARP,
		        expired ? UI_COL_ACCENT : UI_COL_DIM, msg);
		ui_begin_bottom();
		ui_text(16, 80, UI_SHARP, UI_COL_TEXT, "扫码完成后凭据会自动同步至中转服务端。");
		ui_text(16, 110, UI_SHARP, UI_COL_DIM, expired ? "按 X 重新生成二维码   按 B 取消" : "按 B 取消返回");
		ui_end();
	}
	if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
}

/* 分P 一行的显示文本:"P3  标题"(没标题就只有 "P3") */
static void page_label(const BiliPage *pg, char *out, size_t n) {
	if (pg->title[0]) snprintf(out, n, "P%d  %s", pg->page, pg->title);
	else              snprintf(out, n, "P%d", pg->page);
}

/* 【选集页已移进播放器】原来这里有一个 choose_page():开播前的独立一页。
 * 改掉的原因是它决定了上屏能显示什么 —— 跑到那一页时播放器已经退出、
 * 纹理已经释放,上屏没有画面可留,只能另画一套标题+时长的排版。
 * 而「换一集」这个动作本来就发生在看片当中,上屏理应停在暂停的那一帧。
 *
 * 现在它是播放器里的一个子页面(和评论区同构):上屏保持暂停,
 * 下屏整个换成列表。播放器仍然不碰分P 数据 —— 标签和时长从这里传进去,
 * 选中后只回一个下标。
 *
 * 教训:界面归属不该只看「代码放哪儿更整齐」,还要看**它需要什么上下文**。
 * 这一页需要的是「视频还在、只是停住了」,那它就只能待在播放器里。 */


/* 真正开播一条流。cid 由调用方给 —— 多 P 视频必须传**选中那一 P**的 cid,
 * 弹幕、字幕、进度上报全按 cid 走,只有它换对了才是真的换了一集。 */
static void play_stream(BiliVideo *v, int64_t cid, const char *disp_title) {
	set_status("解析播放地址...", "resolving play url...");
	busy_frame("解析播放地址...");
	ui_trace("resolving playurl qn=%d", g_qn);
	char url[2048];
	/* 弹幕先起跑:取流那几个 API 往返是等延迟、不吃带宽的,
	 * 这段时间正好给弹幕下载用,能省下一两秒 */
	if (g_danmaku)
		dm_load_async(cid);
	/* 字幕不在这里拉:此刻正与 取流/弹幕 并发,3DS httpc 在多路并发下
	 * 会把响应张冠李戴(实测:字幕内容是别的视频的)。改为播放真正开始、
	 * 其它请求都收摊之后,由播放器单独去拉(player.c 里 sub_kicked) */
	sub_free();   /* 先清干净,杜绝上一个视频的残留 */
	/* 强制锁定老 3DS 默认清晰度 QN_360 (qn=16) */
	g_qn = QN_360;
	int used_qn = QN_360;
	s_job_bvid = v->bvid; s_job_cid = cid; s_job_url = url;
	s_job_qn = QN_360;
	int r = run_bg(playurl_job, NULL, "解析播放地址(360P)");
	/* 带上原因:光看 r=-1 分不出「没发请求」「请求失败」「接口拒绝」,
	 * 而这三者的修法完全不同 */
	ui_trace("playurl r=%d err=%s", r, bili_last_error());
	if (r != 0 && s_job_cancelled) {
		/* 用户按 B 掐掉的:当作没点过这个视频,别弹错误 */
		set_status("", "playurl cancelled");
		s_busy[0] = 0;
		dm_free();
		sub_free();
		return;
	}
	if (r != 0) {
		{
			const char *why = bili_last_error();
			char msg[128];
			snprintf(msg, sizeof(msg), "取流失败:%s",
			         (why && why[0]) ? why : "可能需登录或视频受限");
			set_status(msg, "playurl failed");
			snprintf(s_busy, sizeof(s_busy), "%s", msg);
		}
		dm_free();   /* 弹幕已经起跑了,不播就得把线程收掉 */
		sub_free();
		return;
	}
	player_set_meta(v->aid, cid, v->bvid);
	if (s_job_timelength_ms <= 0 && v->duration > 0)
		s_job_timelength_ms = (int64_t)v->duration * 1000;
	player_set_duration_ms(s_job_timelength_ms);
	/* 【每次开播都从存档重读弹幕开关】播放页里也能开关弹幕,而那个改动
	 * 落在 player.c 的静态变量上,main.c 的 g_danmaku 并不知道。
	 * 不重读的话,这里会拿一个过期的值把用户刚才的选择覆盖掉。
	 * 存档是两处共同的真相来源,以它为准。 */
	g_danmaku = settings_get("danmaku", g_danmaku ? 1 : 0) != 0;
	player_set_prefs(g_danmaku, g_force_sw, used_qn);
	s_busy[0] = 0;
	player_play(url, disp_title);
	/* 【回列表前把状态条擦掉】播放器开流时借 busy_frame 写过「连接中」
	 * 「载入视频」,那几个字一直留在 s_busy 里 —— 播放期间被视频盖着看
	 * 不见,退出来才露出来,于是列表底下挂着一句早就做完的事。
	 * 状态条写的是"正在做什么",没在做就该是空的。 */
	s_busy[0] = 0;
	ui_trace_sync("exit-path: dm_free");
	dm_free();
	ui_trace_sync("exit-path: sub_free");
	sub_free();
}

static bool playlist_next_cb(char *title_out, size_t n) {
	if (!s_playlist.active) return false;
	for (int i = s_playlist.current_index + 1; i < s_playlist.count; i++) {
		if (s_playlist.items[i].bvid[0] && s_playlist.items[i].title[0]) {
			s_playlist_next_idx = i;
			snprintf(title_out, n, "%s", s_playlist.items[i].title);
			return true;
		}
	}
	if (s_playlist.has_more) {
		BiliVideo next_items[PLAYLIST_PAGE_MAX];
		int next_cnt = 0;
		bool next_more = false;
		if (bili_fav_list(s_playlist.media_id, s_playlist.current_page + 1,
		                  next_items, PLAYLIST_PAGE_MAX, &next_cnt, &next_more) == 0 &&
		    next_cnt > 0) {
			s_playlist.current_page++;
			s_playlist.has_more = next_more;
			s_playlist.count = next_cnt;
			s_playlist.current_index = -1;
			memcpy(s_playlist.items, next_items, sizeof(BiliVideo) * (size_t)next_cnt);
			memcpy(s_list, next_items, sizeof(BiliVideo) * (size_t)next_cnt);
			s_count = next_cnt;
			s_page = s_playlist.current_page;
			s_fav_has_more = next_more;
			s_page_end = next_more ? 0 : s_page;
			s_playlist_next_idx = 0;
			snprintf(title_out, n, "%s", s_playlist.items[0].title);
			return true;
		}
	}
	return false;
}

static void play_selected(void) {
	if (s_sel >= s_count) return;
	if (s_mode == MODE_FAV) {
		s_playlist.active = true;
		s_playlist.media_id = s_fav_media_id;
		s_playlist.current_page = s_page;
		s_playlist.has_more = s_fav_has_more;
		s_playlist.count = s_count;
		s_playlist.current_index = s_sel;
		memcpy(s_playlist.items, s_list, sizeof(BiliVideo) * (size_t)s_count);
	} else {
		s_playlist.active = false;
	}
	s_playlist_next_idx = -1;
	player_set_has_playlist(s_playlist.active);
	BiliVideo *v = s_playlist.active ? &s_playlist.items[s_playlist.current_index] : &s_list[s_sel];
	thumb_stop();
	coin3d_release();

	for (;;) {

	/* 第一件事:停掉封面下载线程。
	 * 它们是唯一绕过 net 串行锁的请求(net_get_img),留着的话
	 * 接下来的 取cid/字幕/弹幕/取流 会与两条封面线程五路并发,
	 * 3DS httpc 在这种压力下会把响应张冠李戴 —— 实测症状就是
	 * "第一次进某视频字幕是别的视频的,退出等一会儿再进就正常"
	 * (等的那会儿封面刚好下完,并发消失) */
	if (v->cid == 0) {
		set_status("获取视频信息...", "fetching cid...");
		busy_frame("获取视频信息...");
		if (bili_get_cid(v->bvid, &v->cid, &v->aid) != 0) {
			/* 注意:不要在这里自动移除条目!曾经这么干过,结果正常视频
			 * 也被误杀(接口对 3DS 的请求风控性 404,视频本身是好的)。
			 * 只显示原因,让用户自己决定 */
			const char *why = bili_last_error();
			char msg[128];
			snprintf(msg, sizeof(msg), "无法播放:%s",
			         (why && why[0]) ? why : "获取 cid 失败");
			set_status(msg, "get cid failed (see console)");
			snprintf(s_busy, sizeof(s_busy), "%s", msg);  /* 状态条留原因 */
			s_busy_minimal = false;
			player_set_has_playlist(false);
			if (!net_is_shutting_down()) coin3d_init();
			if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
			return;
		}
	}
	/* ---- 分 P ----
	 * 只在「可能不止一 P」时才发这个请求:3DS 上一次网络往返几百毫秒,
	 * 而绝大多数视频就一 P。热门/历史/收藏的列表里已经带了分 P 数
	 * (videos / page 字段),推荐和搜索没带 —— 那两条路要多问一次,
	 * 但问完就记在 v->pages 里,同一个视频再进来不会再问。 */
	s_npages = 0;
	if (v->pages != 1) {
		s_job_bvid = v->bvid;
		if (run_bg(pagelist_job, NULL, "检查分P") != 0)
			s_npages = 0;
		if (s_npages > 0) v->pages = s_npages;
		s_busy[0] = 0;
	}

	if (s_npages > 1) {
		/* 选集列表交给播放器画(上屏要保持暂停的画面,所以它必须在
		 * 播放器**里面**)。这两个数组是文件作用域的,播放期间一直有效 ——
		 * 播放器只读不存,别改成栈上的。 */
		for (int i = 0; i < s_npages; i++) {
			page_label(&s_pages[i], s_pg_label[i], sizeof(s_pg_label[i]));
			s_pg_labelp[i] = s_pg_label[i];
			s_pg_dur[i] = s_pages[i].duration;
		}
	}

	if (s_npages > 1) {
		/* 【直接播,不先问】多 P 视频进来就放第一 P(或列表里那个 cid
		 * 对得上的一 P)。开播前横插一个选集页,对「点进去就想看」这个
		 * 最常见的意图是纯粹的摩擦 —— 而绝大多数人点进合集就是从头看。
		 * 想换 P 的,播放中下屏左下角有「选集」按钮。 */
		int cur = 0;
		for (int i = 0; i < s_npages; i++)
			if (s_pages[i].cid == v->cid) { cur = i; break; }
		for (;;) {
			char t[220];
			if (s_pages[cur].title[0])
				snprintf(t, sizeof(t), "P%d %s | %s",
				         s_pages[cur].page, s_pages[cur].title, v->title);
			else
				snprintf(t, sizeof(t), "P%d | %s",
				         s_pages[cur].page, v->title);
			player_set_pages(s_pg_labelp, s_pg_dur, s_npages, cur);
			play_stream(v, s_pages[cur].cid, t);
			/* 【只有在选集里挑了才继续】按 B 退出播放器是「我看完了」,
			 * 不是「我要挑下一集」—— 以前播完无条件弹选集页,
			 * 想走的人得按两次 B。 */
			int pick = player_take_page_pick();
			/* 【自动连播下一 P】看完一集自动接下一集,是合集/课程最自然的
			 * 期待。但只在**自然播到片尾**时才接 —— 按 B 退出是「我不看了」,
			 * 那时候把人带到下一集比不接更糟。 */
			if (pick < 0 && player_ended_naturally() && player_auto_next_fav() && cur + 1 < s_npages) {
				pick = cur + 1;
				ui_trace("自动连播:P%d → P%d", cur + 1, pick + 1);
			}
			if (pick < 0) break;
			/* 系统要关我们:别再开下一段流了 */
			if (net_is_shutting_down() || aptShouldClose()) break;
			cur = pick;
			/* 从第二段起就是「换一集」而不是「开始看」,取流期间
			 * 上屏别退回列表页 */
			s_busy_minimal = true;
		}
		s_busy_minimal = false;
	} else {
		play_stream(v, v->cid, v->title);
	}
	player_set_pages(NULL, NULL, 0, 0);
	if (player_take_auto_next() && s_playlist.active &&
	    s_playlist_next_idx >= 0 && s_playlist_next_idx < s_playlist.count &&
	    !net_is_shutting_down() && !aptShouldClose()) {
		s_playlist.current_index = s_playlist_next_idx;
		s_sel = s_playlist.current_index;
		s_playlist_next_idx = -1;
		v = &s_playlist.items[s_playlist.current_index];
		s_busy_minimal = true;
		continue;
	}
	s_busy_minimal = false;
	break;
	}
	player_set_has_playlist(false);

	/* 【系统正在关我们时别再启动封面下载】否则刚被掐掉的两个 loader 线程
	 * 立刻又被拉起来,接着 thumb_exit 还得把它们收一遍 —— 白白拖长
	 * "Closing software"。 */
	if (!net_is_shutting_down()) coin3d_init();
	if (s_count > 0 && !net_is_shutting_down()) thumb_start(s_list, s_count);
	ui_trace_sync("exit-path: play_video done");
}

/* APT 事件回调(HOME/睡眠/退出)。只做置标志这类轻活,别在回调里干重活 */
static void apt_hook_cb(APT_HookType hook, void *param) {
	(void)param;
	if (hook == APTHOOK_ONSUSPEND || hook == APTHOOK_ONSLEEP) {
		player_notify_suspend();
		/* 封面下载也停一下并掐掉在途那个,否则按 HOME 要等它跑完 */
		thumb_notify_suspend(1);
	} else if (hook == APTHOOK_ONRESTORE || hook == APTHOOK_ONWAKEUP) {
		thumb_notify_suspend(0);
	} else if (hook == APTHOOK_ONEXIT) {
		/* 【HOME → X 卡在 "Closing software" 的解法】
		 * 系统要关掉我们,而 aptMainLoop() 只有主循环转起来才会返回 false。
		 * 主线程要是正卡在一个同步 HTTP 请求里(列表、播放地址都是主线程
		 * 发的,httpc 没有超时),主循环就回不来,系统只能一直等。
		 * 所以在这里把网络整个掐掉并封死:在途的立刻失败,之后的一律拒绝,
		 * 主线程于是很快回到循环、看到 false、走正常清理。
		 * 这一步不可逆 —— 无所谓,ONEXIT 之后不会再回来了。 */
		net_shutdown_begin();
		thumb_notify_suspend(1);
		player_notify_suspend();
	}
}

int main(void) {
	/* 界面本来就该跑在满速上,不必等到播视频才提。Old3DS 上是空操作。
	 *
	 * 【别顺手在这儿加 APT_SetAppCpuTimeLimit】曾经加过,理由是「启动后
	 * 到第一次播放之前界面很卡」。后来实测证明**那个理由是错的** ——
	 * 用固定计算量了一把,播放前后耗时完全一样,主频从头到尾没变过。
	 * 真凶是封面缓存扫描线程在猛敲文件系统(见 thumb.c)。
	 * 而 SetAppCpuTimeLimit 是给「应用要用系统核」用的,常驻着反而可能
	 * 挤占 HOME 菜单所在的那个核心 —— 它留在 play_stream 里就够了。 */
	osSetSpeedupEnable(true);
	ui_init();
	s_ptmu_ok = R_SUCCEEDED(ptmuInit());
	coin3d_init();
	/* HOME/睡眠钩子:挂起时暂停播放。不挂这个钩子的话,按 HOME 后
	 * 下载和解码线程照跑,HOME 菜单卡、回来更卡 */
	{
		static aptHookCookie s_apt_cookie;
		aptHook(&s_apt_cookie, apt_hook_cb, NULL);
	}
	/* 线性内存总量在这里报一次。MVD 工作缓冲、视频输出、音频缓冲全从这里出,
	 * "linear alloc failed" 时先回头看这个数就知道是天生不够还是被吃光了。
	 * 注:.3dsx 走 Homebrew Launcher 拿到的内存通常比装成 .cia 少不少 */
	printf("linear heap free at boot: %luKB\n",
	       (unsigned long)(linearSpaceFree() / 1024));
	/* 普通堆探针:从 16MB 往下折半试 malloc,量出最大可分配块。
	 * "字体 8MB 装不装得下、ffmpeg 够不够用"直接看这个数 */
	{
		size_t probe = 16 * 1024 * 1024;
		void *pp = NULL;
		while (probe >= 64 * 1024 && !(pp = malloc(probe))) probe /= 2;
		if (pp) free(pp);
		ui_trace("boot: linear=%luKB heap-maxblock=%luKB",
		         (unsigned long)(linearSpaceFree() / 1024),
		         (unsigned long)(pp ? probe / 1024 : 0));
	}
	ime_init();   /* 加载拼音词库(约 1MB,失败则输入退化为英文) */
	/* 开流阶段沿用列表页那一屏,状态写在状态条上(见 player.h) */
	player_set_busy_cb(busy_frame);
	player_set_auto_next_cb(playlist_next_cb);

	/* 老 3DS 固定锁定 360P (qn=16),忽略旧存档中的高清晰度配置 */
	g_qn = QN_360;
	settings_init();
	g_danmaku = settings_get("danmaku", g_danmaku ? 1 : 0) != 0;
	g_force_sw = settings_get("force_sw", g_force_sw ? 1 : 0) != 0;
	player_prefs_init();   /* 字幕开关/弹幕字号/字幕字号(存在 player.c) */

	printf("BiliCTR\ninit network...\n");
	if (R_FAILED(net_init())) {
		printf("httpc init failed\n");
	} else {
		net_load_relay_url();
		if (net_has_relay()) {
			bili_init();
			printf("%s\n", bili_logged_in() ? "relay ready (logged in)" : "relay ready");
		} else {
			printf("relay_url not configured\n");
		}
	}

	if (net_has_relay()) {
		load_list();
	} else {
		set_status("未配置中转服务器", "relay unconfigured");
		s_show_first_guide = true;
	}
	ui_bottom_debug(false); /* 启动完成,切到操作提示面板 */
	run_boot_splash(2800);


	while (aptMainLoop()) {
		if (s_show_first_guide) {
			s_show_first_guide = false;
			show_relay_guide_modal(false);
			continue;
		}
		hidScanInput();
		u32 kDown = hidKeysDown();
		(void)0; /* kRepeat 已弃用:上下键改为 单击+长按连续滚动 */
		touchPosition tp = { 0, 0 };
		bool touched = (kDown & KEY_TOUCH) != 0;
		if (touched) hidTouchRead(&tp);

		/* 日志页只用触摸:拖动滚动、双击退出(都在 ui_draw_log 里)。
		 * 方向键/摇杆一律不接管 —— 它们在列表页是选视频用的,
		 * 让同一个键在两个场景做不同的事只会误触 */

		if ((kDown & KEY_START) &&
		    !(hidKeysHeld() & KEY_SELECT)) /* START+SELECT 是强制软解组合键 */
			break;
		if (s_in_fav_pick) {
			if (net_is_shutting_down() || aptShouldClose()) {
				net_shutdown_begin();
				break;
			}
			if (kDown & KEY_B) {
				s_in_fav_pick = false;
				sync_menu_active_and_focus();
				continue;
			}
			if (!ui_console_active() && s_fav_nfolders > 0) {
				if (kDown & KEY_DOWN) {
					s_fav_pick_sel = (s_fav_pick_sel + 1) % s_fav_nfolders;
					ui_list_set_focus(s_fav_pick_sel, s_fav_nfolders);
				}
				if (kDown & KEY_UP) {
					s_fav_pick_sel = (s_fav_pick_sel - 1 + s_fav_nfolders) % s_fav_nfolders;
					ui_list_set_focus(s_fav_pick_sel, s_fav_nfolders);
				}
			}
			bool held_t = (hidKeysHeld() & KEY_TOUCH) != 0;
			bool up_t = (hidKeysUp() & KEY_TOUCH) != 0;
			touchPosition tps = { 0, 0 };
			if (held_t) hidTouchRead(&tps);
			int hit = draw_fav_picker(touched, held_t, up_t, tps.px, tps.py);
			if (ui_console_active()) {
				if (ui_draw_log(touched, held_t, tps.px, tps.py)) {
					s_debug_ui = false;
					ui_bottom_debug(false);
				}
			}
			ui_end();
			int pick = -1;
			if (hit >= 0 && hit < s_fav_nfolders) pick = hit;
			else if ((kDown & KEY_A) && !ui_console_active() &&
			         s_fav_pick_sel >= 0 && s_fav_pick_sel < s_fav_nfolders)
				pick = s_fav_pick_sel;
			if (pick >= 0) {
				s_fav_media_id = s_fav_folders[pick].id;
				snprintf(s_fav_title, sizeof(s_fav_title), "%s",
				         s_fav_folders[pick].title);
				s_in_fav_pick = false;
				s_mode = MODE_FAV;
				sync_menu_active_and_focus();
				s_page = 1;
				load_list();
			}
			continue;
		}
		if (kDown & KEY_B) {
			if (s_in_settings) {
				s_in_settings = false;
			} else if (s_mode == MODE_FAV) {
				enter_fav_picker();
			} else if (s_mode != MODE_RECOMMEND) {
				/* 从搜索/热门/历史(含失败)返回默认的推荐页 */
				s_mode = MODE_RECOMMEND;
				sync_menu_active_and_focus();
				s_page = 1;
				load_list();
			}
		}
		if (!ui_console_active())
		{	/* 选择与滚动。
			 * 十字键:单击移一行(目标缓动滑入);按住超过 300ms 进入
			 * "连续滚动"——视口匀速走、选中项贴边跟随,而不是逐行连发。
			 * 逐行连发即使做了缓动也是节奏性的"平滑跳",体验仍是跳。
			 * 调试台开着时整块跳过:那会儿方向键/摇杆不该动任何东西,
			 * 日志页只用触摸(拖动滚动、双击退出) */
			static u64 hold_t0 = 0;
			if (kDown & KEY_DOWN && s_sel + 1 < s_count) {
				s_sel++;
				hold_t0 = osGetTime();
				float bot = (s_sel + 1) * ROW_H;
				if (bot > s_scroll_t + LIST_H) s_scroll_t = bot - LIST_H;
			}
			if (kDown & KEY_UP && s_sel > 0) {
				s_sel--;
				hold_t0 = osGetTime();
				float top = s_sel * ROW_H;
				if (top < s_scroll_t) s_scroll_t = top;
			}
			u32 held = hidKeysHeld();
			bool long_hold = (held & (KEY_UP | KEY_DOWN)) &&
			                 osGetTime() - hold_t0 > 300;
			if (long_hold && (held & KEY_DOWN)) {
				s_scroll_t += 4.5f;               /* 匀速下滚 */
				int last = (int)((s_scroll_t + LIST_H) / ROW_H) - 1;
				if (last >= s_count) last = s_count - 1;
				if (last > s_sel) s_sel = last;   /* 选中项贴下边缘跟随 */
			}
			if (long_hold && (held & KEY_UP)) {
				s_scroll_t -= 4.5f;               /* 匀速上滚 */
				int firstv = (int)((s_scroll_t + ROW_H - 1) / ROW_H);
				if (firstv < 0) firstv = 0;
				if (firstv < s_sel) s_sel = firstv;  /* 贴上边缘跟随 */
			}
			/* 左摇杆:匀速滚动,不动选中项 */
			circlePosition cp;
			hidCircleRead(&cp);
			if (cp.dy > 24 || cp.dy < -24)
				s_scroll_t -= (float)cp.dy * 0.055f;
			/* 夹取 + 缓动 */
			float maxs = s_count * ROW_H - LIST_H;
			if (maxs < 0) maxs = 0;
			if (s_scroll_t < 0) s_scroll_t = 0;
			if (s_scroll_t > maxs) s_scroll_t = maxs;
			s_scroll += (s_scroll_t - s_scroll) * 0.35f;
			if (s_scroll - s_scroll_t < 0.5f && s_scroll_t - s_scroll < 0.5f)
				s_scroll = s_scroll_t;
		}
		if (kDown & KEY_R) {
			if (s_page_end && s_page >= s_page_end) {
				/* 已经知道到底了:不再发那次注定为空的请求。
				 * 提示照给 —— 按了没反应比按了说"到底了"更让人困惑。 */
				snprintf(s_busy, sizeof(s_busy), "已经是最后一页");
			} else {
				s_page++;
				load_list();
			}
		}
		if (kDown & KEY_L && s_page > 1) { s_page--; load_list(); }
		if (!s_in_settings && !ui_console_active() &&
		    ((kDown & (KEY_DLEFT | KEY_DRIGHT)) ||
		     ((kDown & KEY_SELECT) && !(hidKeysHeld() & KEY_START)))) {
			/* 方向键左右:仅移动 6 宫格预选光标(0..5 循环),不发起网络请求或跳页 */
			if (kDown & KEY_DLEFT)
				s_menu_focus = (s_menu_focus + MENU_CARD_COUNT - 1) % MENU_CARD_COUNT;
			else
				s_menu_focus = (s_menu_focus + 1) % MENU_CARD_COUNT;
		}
		if (!s_in_settings && !ui_console_active() && (kDown & KEY_X)) {
			/* X 键:确认切换到当前预选的频道或进入子页面 */
			switch (s_menu_order[s_menu_focus]) {
			case MENU_CARD_RCMD:
				if (s_mode != MODE_RECOMMEND) {
					s_mode = MODE_RECOMMEND; s_page = 1;
					sync_menu_active_and_focus();
					load_list();
				} else {
					sync_menu_active_and_focus();
				}
				break;
			case MENU_CARD_HOT:
				if (s_mode != MODE_POPULAR) {
					s_mode = MODE_POPULAR; s_page = 1;
					sync_menu_active_and_focus();
					load_list();
				} else {
					sync_menu_active_and_focus();
				}
				break;
			case MENU_CARD_HIST:
				if (!bili_logged_in()) do_login();
				if (bili_logged_in() && s_mode != MODE_HISTORY) {
					s_mode = MODE_HISTORY; s_page = 1;
					sync_menu_active_and_focus();
					load_list();
				} else {
					sync_menu_active_and_focus();
				}
				break;
			case MENU_CARD_FAV:
				if (!bili_logged_in()) do_login();
				if (bili_logged_in()) enter_fav_picker();
				else sync_menu_active_and_focus();
				break;
			case MENU_CARD_SET:
				s_in_settings = true;
				ui_list_reset();
				break;
			case MENU_CARD_LATER:
				if (!bili_logged_in()) do_login();
				if (bili_logged_in() && s_mode != MODE_TOVIEW) {
					s_mode = MODE_TOVIEW; s_page = 1;
					sync_menu_active_and_focus();
					load_list();
				} else {
					sync_menu_active_and_focus();
				}
				break;
			default:
				break;
			}
		}
		if (!s_in_settings && (kDown & KEY_Y)) do_search();
		if (!s_in_settings && (kDown & KEY_A)) {
			if (!net_has_relay()) {
				show_relay_guide_modal(true);
			} else if (s_count == 0) {   /* 列表为空(如启动时没网):A = 重试 */
				printf("retrying...\n");
				bili_init();
				load_list();
			} else {
				play_selected();
				/* 【播放中 HOME→X 卡死的最后一块】播放器是从主循环这一格
				 * 里调进去的。被系统关闭时,播放器自己退得很干净(实测
				 * 全链路 150ms),但返回后**本轮循环还剩大半格没走完** ——
				 * 接下来会照常画一帧列表页,ui_end 里要等 VBlank,而退出
				 * 状态下 GSP 的 VBlank 事件可能永远不来,主线程就吊死在
				 * 那里,永远轮不到下一次 aptMainLoop() 返回 false。
				 * (日志指纹:最后一行是 exit-path: play_video done,
				 * 而 exit: thumb_exit 永远没出现。)
				 * 所以这里直接跳出主循环,别再画这最后一帧。 */
				if (net_is_shutting_down() || aptShouldClose()) {
					/* aptShouldClose 直接问 APT,不吃钩子竞态的亏 */
					net_shutdown_begin();
					ui_trace_sync("exit: bail after playback");
					break;
				}
			}
		}

		/* 同样的兜底给搜索/登录:它们内部也各有一个 aptMainLoop 子循环,
		 * 被关闭时从里面返回后,剩下的这半格循环同样不能再画帧。 */
		if (net_is_shutting_down() || aptShouldClose()) {
			net_shutdown_begin();
			ui_trace_sync("exit: bail before draw");
			break;
		}

		if (s_in_settings) {
			ui_begin();
			/* 松手帧 hidTouchRead 拿不到坐标,而点选正是在松手时判定的 ——
			 * 这里把「按住」的坐标一路带进去,由列表自己记住最后一次 */
			bool held_t = (hidKeysHeld() & KEY_TOUCH) != 0;
			bool up_t = (hidKeysUp() & KEY_TOUCH) != 0;
			touchPosition tps = { 0, 0 };
			if (held_t) hidTouchRead(&tps);
			draw_settings(touched, held_t, up_t, tps.px, tps.py);
			if (ui_console_active()) {
				if (ui_draw_log(touched, held_t, tps.px, tps.py)) {
					s_debug_ui = false;
					ui_bottom_debug(false);
				}
			}
			ui_end();
			if (s_debug_ui && !ui_console_active())
				ui_bottom_debug(true);
			if (s_want_relay_menu) {
				s_want_relay_menu = false;
				open_relay_menu();
			}
			if (kDown & KEY_B) s_in_settings = false;
			continue;
		}

		ListActions act = { 0 };
		draw_list();
		if (ui_console_active()) {
			touchPosition th;
			hidTouchRead(&th);
			bool held = (hidKeysHeld() & KEY_TOUCH) != 0;
			if (ui_draw_log(touched, held, th.px, th.py)) {
				s_debug_ui = false;
				ui_bottom_debug(false);
			}
		} else {
			draw_bottom_list(touched, tp.px, tp.py, &act);
		}
		ui_end();

		if (act.refresh) {
			load_list();
		}
		if (s_want_login) { s_want_login = false; do_login(); }
		if (act.settings) { s_in_settings = true; ui_list_reset(); }
		if (act.popular) {
			if (s_mode != MODE_POPULAR) { s_mode = MODE_POPULAR; s_page = 1; sync_menu_active_and_focus(); load_list(); }
			else sync_menu_active_and_focus();
		}
		if (act.recommend) {
			if (s_mode != MODE_RECOMMEND) { s_mode = MODE_RECOMMEND; s_page = 1; sync_menu_active_and_focus(); load_list(); }
			else sync_menu_active_and_focus();
		}
		if (act.hist) {
			if (!bili_logged_in()) do_login();
			if (bili_logged_in()) {
				s_mode = MODE_HISTORY;
				s_page = 1;
				sync_menu_active_and_focus();
				load_list();
			} else {
				sync_menu_active_and_focus();
			}
		}
		if (act.fav) {
			if (!bili_logged_in()) do_login();
			if (bili_logged_in()) enter_fav_picker();
			else sync_menu_active_and_focus();
		}
		if (act.toview) {
			if (!bili_logged_in()) do_login();
			if (bili_logged_in()) {
				s_mode = MODE_TOVIEW;
				s_page = 1;
				sync_menu_active_and_focus();
				load_list();
			} else {
				sync_menu_active_and_focus();
			}
		}
		if (act.login) {
			do_login();
		}
		if (act.relay) {
			open_relay_menu();
		}
	}

	/* 逐步落盘:万一还是卡在 "Closing software",trace.log 的最后一行
	 * 就指出卡在哪一步。异步日志在进程被杀时来不及写,所以用同步版。 */
	ui_trace_sync("exit: thumb_exit");
	thumb_exit();
	ui_trace_sync("exit: net_exit");
	net_exit();
	ui_trace_sync("exit: ime_exit");
	ime_exit();
	ui_trace_sync("exit: ui_exit");
	coin3d_release();
	if (s_ptmu_ok) { ptmuExit(); s_ptmu_ok = false; }
	ui_exit();
	return 0;
}
