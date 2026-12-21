// test_oled_ui.c — OLED 帧缓冲、版式与动效状态机的主机回归测试（零 IDF 依赖）
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "oled_fb.h"
#include "oled_ui.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, ...) do {                       \
    if (cond) { g_pass++; printf("PASS  "); }       \
    else      { g_fail++; printf("FAIL  "); }       \
    printf(__VA_ARGS__);                            \
    printf("\n");                                   \
} while (0)

#define DT (1.f / 50.f)   // 20ms，与固件 49fps 动画帧率一致

static int count_lit_pixels(const oled_fb_t *fb, int x0, int y0, int x1, int y1)
{
    int n = 0;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            if (oled_fb_get_pixel(fb, x, y)) n++;
        }
    }
    return n;
}

static oled_ui_model_t make_home_model(void)
{
    oled_ui_model_t m;
    memset(&m, 0, sizeof(m));
    strcpy(m.dev_name, "Lampas");
    strcpy(m.ap_ssid, "Lampas-A1B2");
    m.config_page = false;
    m.sta_connected = true;
    m.ap_enabled = false;
    m.offline_mode = false;
    m.master = true;
    m.selected = 0;
    m.lamp[0].on = true;  m.lamp[0].pct = 65;
    m.lamp[1].on = true;  m.lamp[1].pct = 30;
    return m;
}

static void dump_ascii(const char *title, const oled_fb_t *fb)
{
    printf("\n--- %s ---\n", title);
    for (int y = 0; y < OLED_HEIGHT; y += 2) {
        for (int x = 0; x < OLED_WIDTH; x++) {
            int top = oled_fb_get_pixel(fb, x, y);
            int bot = oled_fb_get_pixel(fb, x, y + 1);
            if (top && bot)      putchar('#');
            else if (top)        putchar('^');
            else if (bot)        putchar('v');
            else                 putchar('.');
        }
        putchar('\n');
    }
}

// 1) oled_fb 裁剪、精确圆角轮廓、反色自逆性、指纹敏感性
static void test_fb_primitives(void)
{
    oled_fb_t fb;
    oled_fb_init(&fb);

    // 裁剪区验证
    oled_fb_set_clip(&fb, 10, 5, 20, 10);
    oled_fb_fill_rect(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT, 1);
    CHECK(count_lit_pixels(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT) == 20 * 10,
          "裁剪区只允许区域内写入（亮点数 %d == 200）",
          count_lit_pixels(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT));
    CHECK(oled_fb_get_pixel(&fb, 9, 5) == 0 && oled_fb_get_pixel(&fb, 10, 5) == 1,
          "裁剪区左边界精确");
    CHECK(oled_fb_get_pixel(&fb, 29, 14) == 1 && oled_fb_get_pixel(&fb, 30, 14) == 0,
          "裁剪区右边界精确");

    // 精确 1px 圆角框：r=3, h=7 时内侧 (x+2, y+2) 必须是暗的（旧实现会填实导致内弧粘连）
    oled_fb_clear(&fb);
    oled_fb_round_rect(&fb, 10, 10, 30, 7, 3, 1);
    CHECK(oled_fb_get_pixel(&fb, 10, 10) == 0, "圆角框左上角尖点未点亮");
    CHECK(oled_fb_get_pixel(&fb, 13, 10) == 1, "圆角框上直边点亮");
    CHECK(oled_fb_get_pixel(&fb, 12, 12) == 0, "圆角框内侧 (x+2,y+2) 保持空心");
    CHECK(oled_fb_get_pixel(&fb, 10, 13) == 1, "圆角框左端中点点亮");

    // 虚线圆角胶囊：奇宽 83px 下左右圆弧衔接完全对称，且中间无相邻重叠亮点
    oled_fb_clear(&fb);
    oled_fb_round_rect_dotted(&fb, 44, 12, 83, 7, 3);
    CHECK(oled_fb_get_pixel(&fb, 47, 12) == 1 && oled_fb_get_pixel(&fb, 123, 12) == 1 &&
          oled_fb_get_pixel(&fb, 47, 18) == 1 && oled_fb_get_pixel(&fb, 123, 18) == 1,
          "虚线圆角胶囊左右圆弧衔接对称无缺口");
    int adj_pairs = 0;
    for (int x = 47; x < 123; x++) {
        if (oled_fb_get_pixel(&fb, x, 12) && oled_fb_get_pixel(&fb, x + 1, 12)) adj_pairs++;
    }
    CHECK(adj_pairs == 0, "虚线圆角胶囊中点无相邻重叠亮点（实际 %d）", adj_pairs);

    // 反色圆角胶囊的自逆性：XOR 两次必须与原帧逐字节一致（证明无像素被重复翻转）
    oled_fb_clear(&fb);
    oled_fb_draw_str(&fb, 3, 12, "L1", 1);
    uint32_t h0 = oled_fb_hash(&fb);
    oled_fb_invert_round_rect(&fb, 0, 11, 18, 9, 2);
    uint32_t h1 = oled_fb_hash(&fb);
    oled_fb_invert_round_rect(&fb, 0, 11, 18, 9, 2);
    uint32_t h2 = oled_fb_hash(&fb);
    CHECK(h1 != h0, "反色胶囊确实改变了帧缓冲");
    CHECK(h2 == h0, "反色胶囊执行两次精确还原（无重复翻转像素）");

    // 指纹对单点变化敏感
    oled_fb_set_pixel(&fb, 127, 31, 1);
    CHECK(oled_fb_hash(&fb) != h0, "单像素变化触发指纹更新");
}

// 2) 启动动画与按键跳过
static void test_boot_and_skip(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb;
    oled_fb_init(&fb);
    oled_ui_init(&ui, &m);

    CHECK(ui.phase == OLED_UI_PHASE_BOOT, "初始化后进入 BOOT 阶段");
    CHECK(oled_ui_is_animating(&ui, &m), "BOOT 阶段需要高帧率刷新");

    // 推进到停留期，应绘制出居中 Logo
    for (int i = 0; i < 35; i++) oled_ui_tick(&ui, &m, DT);   // 0.70s
    oled_ui_render(&ui, &m, &fb);
    int lit = count_lit_pixels(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT);
    CHECK(lit > 80, "BOOT 停留帧亮点数充足（%d）", lit);

    // 推进完剩余启动动画，自动进入 ACTIVE
    for (int i = 0; i < 60; i++) oled_ui_tick(&ui, &m, DT);   // +1.20s > 1.60s
    CHECK(ui.phase == OLED_UI_PHASE_ACTIVE, "启动动画结束后进入 ACTIVE");

    // 测试跳过启动动画
    oled_ui_init(&ui, &m);
    oled_ui_skip_boot(&ui);
    CHECK(ui.phase == OLED_UI_PHASE_ACTIVE, "skip_boot 立即切入 ACTIVE");
    CHECK(ui.home_intro_p >= 0.999f, "skip_boot 后滑条直接就位");
}

// 3) 选中胶囊弹簧滑动 + 亮度滑条弹簧 + 静止后停止刷屏
static void test_home_springs_and_idle(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb;
    oled_fb_init(&fb);
    oled_ui_init(&ui, &m);
    oled_ui_skip_boot(&ui);

    // 初始静止：短设备名 + STA 已连 + 无弹簧运动 → 不应持续高帧率动画
    oled_ui_tick(&ui, &m, DT);
    CHECK(!oled_ui_is_animating(&ui, &m), "静止主页返回 animating=false，节省 I2C");

    // 切换选中 L1 -> L2（模拟静止 100ms 后突然短按的大 dt，不能首帧瞬移跳过动画）
    m.selected = 1;
    oled_ui_tick(&ui, &m, 0.100f);
    CHECK(oled_ui_is_animating(&ui, &m), "切换选中路后进入动画态");
    CHECK(ui.sel_spring.value < 15.0f,
          "静止 100ms 后首帧不瞬移，平滑起步（y=%.2f）", ui.sel_spring.value);
    for (int i = 0; i < 4; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(ui.sel_spring.value > 13.0f && ui.sel_spring.value < 22.0f,
          "选中胶囊处于平滑滑动途中（y=%.2f）", ui.sel_spring.value);

    for (int i = 0; i < 60; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(fabsf(ui.sel_spring.value - 22.0f) < 0.01f,
          "选中胶囊收敛到第 2 路（y=%.2f）", ui.sel_spring.value);

    // 调节亮度 65% -> 100%
    m.lamp[0].pct = 100;
    oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_is_animating(&ui, &m), "亮度变动唤醒滑条弹簧");
    for (int i = 0; i < 80; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(fabsf(ui.bar_spring[0].value - 100.f) < 0.01f,
          "滑条弹簧收敛到 100%%（实际 %.2f）", ui.bar_spring[0].value);
    CHECK(!oled_ui_is_animating(&ui, &m), "弹簧收敛后恢复静止态");

    // 验证滑条内部左右圆弧处紧贴外框、无暗缝（bx=45, bw=83, 右端贴齐 x=127, ty=12）
    oled_ui_render(&ui, &m, &fb);
    CHECK(oled_fb_get_pixel(&fb, 47, 13) == 1 &&
          oled_fb_get_pixel(&fb, 46, 14) == 1 &&
          oled_fb_get_pixel(&fb, 46, 15) == 1 &&
          oled_fb_get_pixel(&fb, 47, 17) == 1,
          "滑条左侧圆弧内填充紧贴外框无暗缝");
    CHECK(oled_fb_get_pixel(&fb, 125, 13) == 1 &&
          oled_fb_get_pixel(&fb, 126, 15) == 1 &&
          oled_fb_get_pixel(&fb, 125, 17) == 1,
          "100%% 时滑条右侧圆弧内填充紧贴外框无暗缝");

    // 验证 Y/W 通道位置调换后两行字形确实互换
    uint32_t h_normal = oled_fb_hash(&fb);
    m.lamp_swap = true;
    oled_ui_render(&ui, &m, &fb);
    CHECK(oled_fb_hash(&fb) != h_normal, "lamp_swap=true 调换 Y/W 显示位置");
    m.lamp_swap = false;
    oled_ui_render(&ui, &m, &fb);
    CHECK(oled_fb_hash(&fb) == h_normal, "lamp_swap=false 恢复默认 Y/W 位置");

    // 百分比数字逐位滚动动画：100% -> 95% 触发百/十/个位下滚，随后 95% -> 90% 仅个位下滚
    m.lamp[0].pct = 95;
    for (int i = 0; i < 60; i++) oled_ui_tick(&ui, &m, DT);
    m.lamp[0].pct = 90;
    oled_ui_tick(&ui, &m, DT);
    CHECK(ui.digits[0][1].t >= 1.f && ui.digits[0][2].t < 1.f,
          "95%%->90%% 仅个位触发滚动，十位保持静止");
    CHECK(ui.digits[0][2].dir == -1, "亮度减小触发向下滚动（dir=%d）", ui.digits[0][2].dir);

    oled_ui_render(&ui, &m, &fb);
    // 严格裁剪在行槽 y=11..19 内，不向 y=10 或 y=20 溢出
    CHECK(count_lit_pixels(&fb, 17, 10, 35, 11) == 0 &&
          count_lit_pixels(&fb, 17, 20, 35, 21) == 0,
          "数字滚动严格裁剪在 9px 行槽内无溢出");
    for (int i = 0; i < 60; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(ui.digits[0][2].t >= 1.f && ui.digits[0][2].new_ch == '0',
          "数字滚动按期完成并定格在 '0'");
    oled_ui_render(&ui, &m, &fb);

    // 连续两帧渲染指纹完全一致
    uint32_t h1 = oled_fb_hash(&fb);
    oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb);
    uint32_t h2 = oled_fb_hash(&fb);
    CHECK(h1 == h2, "静止态连续渲染帧缓冲逐字节一致");
}

// 4) 顶栏动态拨动开关 + 关灯柔暗屏对比度 + 虚线轨道
static void test_master_switch_and_dim_contrast(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb_on, fb_off;
    oled_fb_init(&fb_on);
    oled_fb_init(&fb_off);
    oled_ui_init(&ui, &m);
    oled_ui_skip_boot(&ui);

    // 开灯态：对比度为正常高亮档，顶栏开关实心亮胶囊 + 右侧暗圆点，顶部分隔线为实线
    oled_ui_render(&ui, &m, &fb_on);
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_ON,
          "开灯态对比度为高亮档（%d）", oled_ui_contrast(&ui));
    CHECK(oled_fb_get_pixel(&fb_on, 108, 3) == 1 && oled_fb_get_pixel(&fb_on, 113, 3) == 0,
          "开灯态顶栏拨动开关为实心亮胶囊 + 右暗圆点");
    CHECK(count_lit_pixels(&fb_on, 0, 8, OLED_WIDTH, 9) == OLED_WIDTH,
          "开灯态顶部分隔线为实线（亮点数 %d == 128）",
          count_lit_pixels(&fb_on, 0, 8, OLED_WIDTH, 9));

    // 关闭总开关 → 滑块弹簧平滑左移、对比度平滑降暗、两路滑条归零
    m.master = false;
    oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_is_animating(&ui, &m), "关闭总开关唤醒拨动开关与柔暗对比度弹簧");
    for (int i = 0; i < 2; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(ui.sw_spring.value > 0.05f && ui.sw_spring.value < 0.95f,
          "拨动开关处于平滑左移途中（p=%.2f）", ui.sw_spring.value);

    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(fabsf(ui.sw_spring.value) < 0.01f, "拨动开关收敛到左侧 OFF（%.2f）", ui.sw_spring.value);
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_OFF,
          "关灯态对比度柔和降暗到低亮档（%d）", oled_ui_contrast(&ui));
    CHECK(fabsf(ui.bar_spring[0].value) < 0.01f && fabsf(ui.bar_spring[1].value) < 0.01f,
          "总开关关后两路滑条都归零（%.2f / %.2f）",
          ui.bar_spring[0].value, ui.bar_spring[1].value);

    oled_ui_render(&ui, &m, &fb_off);
    CHECK(oled_fb_get_pixel(&fb_off, 107, 3) == 1 && oled_fb_get_pixel(&fb_off, 112, 3) == 0,
          "关灯态顶栏拨动开关为空心框 + 左亮圆点");
    CHECK(count_lit_pixels(&fb_off, 0, 8, OLED_WIDTH, 9) == OLED_WIDTH / 2,
          "关灯态顶部分隔线为虚线（亮点数 %d == 64）",
          count_lit_pixels(&fb_off, 0, 8, OLED_WIDTH, 9));

    // 蓝牙标识严格绑定无线控制器状态：未绑定不显示（开关居右 x=104..116）；已绑定常亮（x=112..116，开关左移 x=95..107）；配对中闪烁
    m.ble_bound = false;
    m.ble_pairing = false;
    oled_ui_render(&ui, &m, &fb_on);
    CHECK(count_lit_pixels(&fb_on, 95, 0, 104, 7) == 0 &&
          oled_fb_get_pixel(&fb_on, 104, 3) == 1,
          "未绑定无线控制器：不显示蓝牙符文，开关紧贴右侧 x=104");
    m.ble_bound = true;
    oled_ui_render(&ui, &m, &fb_on);
    CHECK(count_lit_pixels(&fb_on, 112, 0, 117, 7) > 10 &&
          oled_fb_get_pixel(&fb_on, 95, 3) == 1,
          "已绑定无线控制器：显示 5x7 蓝牙符文，开关左移至 x=95");
    m.ble_bound = false;
    m.ble_pairing = true;
    CHECK(oled_ui_is_animating(&ui, &m), "蓝牙配对中保持动画刷新以驱动闪烁");
    m.ble_pairing = false;

    // 重新开总开关 → 开关右移且对比度回升
    m.master = true;
    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(fabsf(ui.sw_spring.value - 1.f) < 0.01f, "重新开灯后拨动开关收敛到右侧 ON");
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_ON, "重新开灯后对比度恢复高亮档");

    // 息屏前 5s 预变暗预告：对比度平滑降至 OLED_UI_CONTRAST_DIM，取消后回升
    m.idle_dim = true;
    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_DIM,
          "idle_dim=true 时对比度平滑降至预变暗档（%d）", oled_ui_contrast(&ui));
    m.idle_dim = false;
    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_ON,
          "idle_dim=false 后对比度恢复高亮档（%d）", oled_ui_contrast(&ui));
}

// 5) 页面水平切换与长 SSID 跑马灯
static void test_config_page_transition_and_marquee(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb_a, fb_b;
    oled_fb_init(&fb_a);
    oled_fb_init(&fb_b);
    oled_ui_init(&ui, &m);
    oled_ui_skip_boot(&ui);

    // 切到配网页 + 32 字符长热点名
    m.config_page = true;
    m.sta_connected = false;
    m.ap_enabled = true;
    strcpy(m.ap_ssid, "Lampas-VeryLongCustomHotspotName");
    oled_ui_tick(&ui, &m, DT);
    CHECK(ui.page_trans_p < 1.f, "切换到配网页触发水平过渡动画");

    for (int i = 0; i < 20; i++) oled_ui_tick(&ui, &m, DT);   // 0.40s > 0.28s
    CHECK(ui.page_trans_p >= 1.f, "页面切换动画按期完成");

    // 跑马灯测试：t=0.4s（停顿期）vs t=2.8s（滚动期）SSID 区域应不同
    oled_ui_render(&ui, &m, &fb_a);
    for (int i = 0; i < 120; i++) oled_ui_tick(&ui, &m, DT);  // +2.4s
    oled_ui_render(&ui, &m, &fb_b);
    CHECK(oled_fb_hash(&fb_a) != oled_fb_hash(&fb_b),
          "超长 AP SSID 触发跑马灯平滑滚动");
}

// 6) 休眠收幕与唤醒展幕
static void test_sleep_and_wake_curtain(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb;
    oled_fb_init(&fb);
    oled_ui_init(&ui, &m);
    oled_ui_skip_boot(&ui);

    oled_ui_render(&ui, &m, &fb);
    int full_lit = count_lit_pixels(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT);

    oled_ui_request_sleep(&ui);
    CHECK(ui.phase == OLED_UI_PHASE_SLEEPING, "请求休眠进入 SLEEPING 收幕态");
    CHECK(!oled_ui_ready_to_sleep(&ui), "收幕完成前不立即关屏");

    // 中途帧：亮点数收缩且对比度正在下降（0.26s 中段 6 帧 = 0.12s）
    for (int i = 0; i < 6; i++) oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb);
    int mid_lit = count_lit_pixels(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT);
    uint8_t mid_c = oled_ui_contrast(&ui);
    CHECK(mid_lit < full_lit, "收幕中途亮点数收缩（%d < %d）", mid_lit, full_lit);
    CHECK(mid_c < OLED_UI_CONTRAST_ON && mid_c > 0, "休眠中途对比度平滑淡出（%d）", mid_c);

    // 收幕完成（+10 帧 = 0.32s > 0.26s）
    for (int i = 0; i < 10; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_ready_to_sleep(&ui), "收幕完成后 ready_to_sleep=true");
    CHECK(oled_ui_contrast(&ui) == 0, "ASLEEP 态对比度归零");
    oled_ui_render(&ui, &m, &fb);
    CHECK(count_lit_pixels(&fb, 0, 0, OLED_WIDTH, OLED_HEIGHT) == 0,
          "ASLEEP 态渲染全黑");

    // 唤醒柔光淡入：刚唤醒瞬间对比度必须为 0（彻底消除突亮），随后平滑抬升
    m.lamp[0].pct = 90;
    oled_ui_wake(&ui, &m);
    CHECK(ui.phase == OLED_UI_PHASE_WAKING, "唤醒进入 WAKING 淡入展幕态");
    CHECK(oled_ui_contrast(&ui) == 0, "唤醒首帧对比度为 0，无突亮闪烁");
    CHECK(fabsf(ui.bar_spring[0].value - 90.f) < 0.01f,
          "唤醒时弹簧对齐最新状态，避免旧值闪现");

    // 中途帧（0.30s 中段 7 帧 = 0.14s）：对比度柔和爬升，远未突亮到顶
    for (int i = 0; i < 7; i++) oled_ui_tick(&ui, &m, DT);
    uint8_t wake_mid_c = oled_ui_contrast(&ui);
    CHECK(wake_mid_c > 5 && wake_mid_c < (OLED_UI_CONTRAST_ON * 2 / 3),
          "唤醒中段对比度柔和爬升（%d）", wake_mid_c);

    for (int i = 0; i < 12; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(ui.phase == OLED_UI_PHASE_ACTIVE, "展幕淡入完成后回到 ACTIVE");
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_ON,
          "唤醒完成后对比度到达目标亮度（%d）", oled_ui_contrast(&ui));
}

// 7) 风格化开屏动画（反色胶囊扫光 / 机械翻牌解码）与实时重播预览
static void test_boot_styles_and_replay(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb0, fb1, fb2;
    oled_fb_init(&fb0);
    oled_fb_init(&fb1);
    oled_fb_init(&fb2);

    // 分别在 t = 0.44s（22 帧）采样三种风格，画面均非空且互不相同
    m.boot_style = OLED_BOOT_BEAM;
    oled_ui_init(&ui, &m);
    for (int i = 0; i < 22; i++) oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb0);
    int lit0 = count_lit_pixels(&fb0, 0, 0, OLED_WIDTH, OLED_HEIGHT);

    m.boot_style = OLED_BOOT_PILL_WIPE;
    oled_ui_init(&ui, &m);
    for (int i = 0; i < 22; i++) oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb1);
    int lit1 = count_lit_pixels(&fb1, 0, 0, OLED_WIDTH, OLED_HEIGHT);

    m.boot_style = OLED_BOOT_DECODE;
    oled_ui_init(&ui, &m);
    // 早期帧 t=0.04s：从左到右依次出现，左侧字符已亮、最右侧字符尚为空白
    for (int i = 0; i < 2; i++) oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb2);
    CHECK(count_lit_pixels(&fb2, 24, 8, 42, 22) > 0 &&
          count_lit_pixels(&fb2, 86, 8, 104, 22) == 0,
          "DECODE 早期帧从左到右依次出现（右端尚空白）");
    for (int i = 0; i < 20; i++) oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb2);
    int lit2 = count_lit_pixels(&fb2, 0, 0, OLED_WIDTH, OLED_HEIGHT);

    CHECK(lit0 > 20 && lit1 > 100 && lit2 > 20,
          "三种开屏风格中段帧均正常绘制（lit=%d/%d/%d）", lit0, lit1, lit2);
    CHECK(oled_fb_hash(&fb0) != oled_fb_hash(&fb1) &&
          oled_fb_hash(&fb1) != oled_fb_hash(&fb2) &&
          oled_fb_hash(&fb0) != oled_fb_hash(&fb2),
          "三种开屏风格中段帧视觉互异");

    // 验证 DECODE 风格在 0.84s..1.14s 期间底部光束下方出现 6px 扫光高光
    for (int i = 0; i < 28; i++) oled_ui_tick(&ui, &m, DT);   // t = 1.00s
    oled_ui_render(&ui, &m, &fb2);
    // "Lampas" scale=2: th=14, cy=8, beam_y = 8+14+3 = 25, 扫光在 y=26
    int glint_px = count_lit_pixels(&fb2, 0, 26, OLED_WIDTH, 27);
    CHECK(glint_px == 6, "DECODE 风格锁定后保留 6px 底部扫光（实际 %d px）", glint_px);

    // 走完开屏进入 ACTIVE，再调用 oled_ui_replay_boot() 应立即从头重播
    for (int i = 0; i < 30; i++) oled_ui_tick(&ui, &m, DT);   // t = 1.60s > 1.46s
    CHECK(ui.phase == OLED_UI_PHASE_ACTIVE, "DECODE 风格按期进入 ACTIVE");

    m.boot_style = OLED_BOOT_PILL_WIPE;
    oled_ui_replay_boot(&ui, &m);
    CHECK(ui.phase == OLED_UI_PHASE_BOOT && ui.phase_t == 0.f,
          "oled_ui_replay_boot() 重置到 BOOT phase_t=0");
    CHECK(oled_ui_is_animating(&ui, &m), "重播期间 is_animating=true");

    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(ui.phase == OLED_UI_PHASE_ACTIVE, "PILL_WIPE 重播按期完成并回到 ACTIVE");
}

// 8) OTA 升级进度页面：高亮对比度、低频刷新、进度条像素单调增长
static void test_ota_progress_view(void)
{
    oled_ui_model_t m = make_home_model();
    m.master = false;   // 即使原本关灯柔暗，进入 OTA 也应升至高亮档
    oled_ui_t ui;
    oled_fb_t fb0, fb50, fb100;
    oled_fb_init(&fb0);
    oled_fb_init(&fb50);
    oled_fb_init(&fb100);
    oled_ui_init(&ui, &m);
    oled_ui_skip_boot(&ui);
    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_OFF, "OTA 前关灯态为低亮档");

    m.ota_active = true;
    m.ota_pct = 0;
    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    CHECK(oled_ui_contrast(&ui) == OLED_UI_CONTRAST_ON, "OTA 期间强制恢复高亮对比度");
    CHECK(!oled_ui_is_animating(&ui, &m), "OTA 期间关闭高频动画刷新以节省 I2C/CPU");
    oled_ui_render(&ui, &m, &fb0);

    m.ota_pct = 50;
    oled_ui_render(&ui, &m, &fb50);

    m.ota_pct = 100;
    oled_ui_render(&ui, &m, &fb100);

    int bar0   = count_lit_pixels(&fb0,   4, 17, 124, 22);
    int bar50  = count_lit_pixels(&fb50,  4, 17, 124, 22);
    int bar100 = count_lit_pixels(&fb100, 4, 17, 124, 22);
    CHECK(bar0 == 0 && bar50 > 150 && bar100 > bar50 * 3 / 2,
          "OTA 进度条内部填充随进度单调增长（0%%=%d, 50%%=%d, 100%%=%d）",
          bar0, bar50, bar100);
    CHECK(oled_fb_hash(&fb0) != oled_fb_hash(&fb50) &&
          oled_fb_hash(&fb50) != oled_fb_hash(&fb100),
          "不同 OTA 进度渲染帧指纹互异");
}

static void run_visual_preview(void)
{
    oled_ui_model_t m = make_home_model();
    oled_ui_t ui;
    oled_fb_t fb;
    oled_fb_init(&fb);
    oled_ui_init(&ui, &m);

    oled_ui_skip_boot(&ui);
    oled_ui_render(&ui, &m, &fb);
    dump_ascii("1) HOME ON (Top-bar ON switch + gapless capsules)", &fb);

    m.master = false;
    for (int i = 0; i < 100; i++) oled_ui_tick(&ui, &m, DT);
    oled_ui_render(&ui, &m, &fb);
    dump_ascii("2) HOME OFF (Top-bar OFF switch + dotted tracks + dim contrast)", &fb);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--preview") == 0) {
        run_visual_preview();
        return 0;
    }

    printf("=== oled_ui / oled_fb 主机测试 ===\n\n");
    test_fb_primitives();
    test_boot_and_skip();
    test_home_springs_and_idle();
    test_master_switch_and_dim_contrast();
    test_config_page_transition_and_marquee();
    test_sleep_and_wake_curtain();
    test_boot_styles_and_replay();
    test_ota_progress_view();
    printf("\n=== 结果: %d passed, %d failed ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
