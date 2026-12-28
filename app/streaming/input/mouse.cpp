#include "input.h"

// ============================================================================
// 外部绝对坐标注入 - UDP 事件驱动版 (高频模拟真人操作, 20ms 级)
// ----------------------------------------------------------------------------
// 原理: 脚本每次 MoveTo 直接发一个 UDP 包到 127.0.0.1:47999,
//       补丁的接收线程收到后立即调用 LiSendMousePositionEvent 发包。
//       无轮询、无采样延迟、无丢点, 20ms 甚至 5ms 间隔都能精确还原。
//
// 双通道设计:
//   - UDP 通道 (主): 事件驱动, 精确, 用于高频移动
//   - 文件通道 (备): 保留原 moonlight_pos.txt 轮询, 兼容旧脚本 / 手动测试
//
// UDP 协议: 纯 ASCII 文本单行, 最后一个 ':' 之后为通道名
//   x,y[:CH] / x,y,w,h[:CH]          绝对坐标 (x,y 为 stream 坐标, 默认参考尺寸 1280x960)
//   BTN:<btn>:<1|0>:CH               鼠标按键 (1左 2中 3右 4X1 5X2; 1按下 0松开)
//   KEY:<vk>:<1|0>[:<mods>]:CH       键盘 (Win32 VK; 1按下 0松开; mods 位掩码, 0x10=扩展键)
//   WHL:<clicks>:CH                  滚轮 (clicks = delta/120, 有符号)
//   REL:<dx>,<dy>:CH                 相对位移 (键鼠同步游戏模式; 走 LiSendMouseMoveEvent,
//                                    避免游戏用 Raw Input 读鼠标时每 20ms 的绝对跳变变成漂移)
//   注: 事件包必须带通道名; 集中转发器会把 :IP 自动改写为 :通道名 再投递
// 端口: 默认 47999 (避开 Sunshine 的 47989/47990), 可用环境变量 MOONLIGHT_UDP_PORT 改, 支持多开
// 通道: 可选环境变量 MOONLIGHT_UDP_CHANNEL, 设置后只接受包内携带的相同通道名, 防止多开串台
// 启动: 进程启动时即开启 UDP 接收线程, 不依赖窗口内首次鼠标点击
//       (修复: 关闭串流窗口后重新打开, 若未点击窗口内部, 坐标包被静默丢弃)
// 适用模式: 相对鼠标模式 (不要加 --absolute-mouse)
// ============================================================================
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#endif

// ---------- 文件通道 (兼容保留) ----------
static SDL_TimerID g_ExtMouseTimer = 0;
static int g_ExtLastX = -1;
static int g_ExtLastY = -1;
static int g_ExtIdleTicks = 0;

static const char* extMousePosFilePath()
{
    const char* custom = SDL_getenv("MOONLIGHT_POS_FILE");
    if (custom != nullptr && custom[0] != '\0') {
        return custom;
    }
    return "moonlight_pos.txt";
}

// 统一发包入口: 两通道共用, 含边界钳制
static void extSendPosition(int x, int y, int w, int h)
{
    if (w <= 0) w = 1280;
    if (h <= 0) h = 960;
    if (x > w) x = w;
    if (y > h) y = h;
    LiSendMousePositionEvent((short)x, (short)y, (short)w, (short)h);
}

static Uint32 SDLCALL extMouseTimerCallback(Uint32 interval, void* param)
{
    (void)param;
    const char* path = extMousePosFilePath();
    FILE* fp = fopen(path, "r");
    if (fp == nullptr) {
        if (++g_ExtIdleTicks > 600) {
            SDL_RemoveTimer(g_ExtMouseTimer);
            g_ExtMouseTimer = 0;
            g_ExtIdleTicks = 0;
            return 0;
        }
        return interval;
    }
    g_ExtIdleTicks = 0;
    char line[128] = {0};
    if (fgets(line, sizeof(line), fp) != nullptr) {
        fclose(fp);
        int x = -1, y = -1, w = 1280, h = 960;
        if (sscanf(line, "%d,%d,%d,%d", &x, &y, &w, &h) >= 2 &&
            x >= 0 && y >= 0 && w > 0 && h > 0) {
            if (x != g_ExtLastX || y != g_ExtLastY) {
                g_ExtLastX = x;
                g_ExtLastY = y;
                extSendPosition(x, y, w, h);
            }
        }
    } else {
        fclose(fp);
    }
    return interval;
}

// ---------- UDP 通道 (主, 事件驱动) ----------
// 端口可由环境变量配置, 多开时每个 Moonlight 实例给一个独立端口
static int extUdpPort()
{
    const char* s = SDL_getenv("MOONLIGHT_UDP_PORT");
    if (s != nullptr && s[0] != '\0') {
        int p = SDL_atoi(s);
        if (p > 0 && p <= 65535) return p;
    }
    return 47999;
}

// 通道名: 设置后只接受 UDP 包里第三个字段(名字)匹配的包, 防串台
static const char* extUdpChannel()
{
    const char* s = SDL_getenv("MOONLIGHT_UDP_CHANNEL");
    return (s != nullptr && s[0] != '\0') ? s : nullptr;
}

#ifdef _WIN32
static SOCKET g_ExtUdpSock = INVALID_SOCKET;
static SDL_Thread* g_ExtUdpThread = nullptr;
static volatile bool g_ExtUdpRun = false;

// 统一解析 UDP 文本包: 最后一个 ':' 之后为通道名, 之前为载荷
static void extHandleUdpPacket(const char* buf, const char* myChannel)
{
    char body[128] = {0};
    char packetChannel[64] = {0};
    const char* colon = strrchr(buf, ':');
    if (colon != nullptr) {
        strncpy(packetChannel, colon + 1, sizeof(packetChannel) - 1);
        size_t len = (size_t)(colon - buf);
        if (len >= sizeof(body)) len = sizeof(body) - 1;
        memcpy(body, buf, len);
        body[len] = '\0';
    } else {
        strncpy(body, buf, sizeof(body) - 1);
    }
    // 本实例若设了 MOONLIGHT_UDP_CHANNEL, 只接受通道名匹配的包, 防多开串台
    if (myChannel != nullptr && strcmp(packetChannel, myChannel) != 0) {
        return;
    }

    // 鼠标按键: BTN:<btn>:<1|0>[:CH]
    if (strncmp(body, "BTN:", 4) == 0) {
        int btn = 0, act = 0;
        if (sscanf(body + 4, "%d:%d", &btn, &act) == 2 &&
            btn >= BUTTON_LEFT && btn <= BUTTON_X2) {
            LiSendMouseButtonEvent(act ? BUTTON_ACTION_PRESS : BUTTON_ACTION_RELEASE, btn);
        }
        return;
    }
    // 键盘: KEY:<vk>:<1|0>[:<mods>][:CH]
    if (strncmp(body, "KEY:", 4) == 0) {
        int vk = 0, act = 0, mods = 0;
        int n = sscanf(body + 4, "%d:%d:%d", &vk, &act, &mods);
        if (n >= 2 && vk >= 0 && vk <= 255) {
            LiSendKeyboardEvent((short)vk, act ? KEY_ACTION_DOWN : KEY_ACTION_UP,
                                (char)(mods & 0x1F));
        }
        return;
    }
    // 滚轮: WHL:<clicks>[:CH]
    if (strncmp(body, "WHL:", 4) == 0) {
        int clicks = 0;
        if (sscanf(body + 4, "%d", &clicks) == 1 &&
            clicks >= -127 && clicks <= 127 && clicks != 0) {
            LiSendScrollEvent((signed char)clicks);
        }
        return;
    }
    // 相对位移: REL:<dx>,<dy>[:CH] (键鼠同步游戏模式)
    // 与源端物理鼠标的相对输入语义一致; 绝对坐标包在游戏内会被当作
    // 额外的相对量并持续漂移, 故目标端移动改走这一路。
    if (strncmp(body, "REL:", 4) == 0) {
        int dx = 0, dy = 0;
        if (sscanf(body + 4, "%d,%d", &dx, &dy) == 2 &&
            dx >= -32768 && dx <= 32767 && dy >= -32768 && dy <= 32767 &&
            (dx != 0 || dy != 0)) {
            LiSendMouseMoveEvent((short)dx, (short)dy);
        }
        return;
    }
    // 绝对坐标: x,y[:CH] / x,y,w,h[:CH] (兼容旧脚本)
    int x = -1, y = -1, w = 1280, h = 960;
    if (sscanf(body, "%d,%d,%d,%d", &x, &y, &w, &h) >= 2 &&
        x >= 0 && y >= 0 && w > 0 && h > 0) {
        extSendPosition(x, y, w, h);
    }
}

static int SDLCALL extUdpReceiveThread(void* param)
{
    (void)param;
    char buf[128];
    // 100ms 接收超时, 便于退出线程时检查 g_ExtUdpRun
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 100000;
    setsockopt(g_ExtUdpSock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));

    const char* myChannel = extUdpChannel();
    while (g_ExtUdpRun) {
        int n = recvfrom(g_ExtUdpSock, buf, sizeof(buf) - 1, 0, nullptr, nullptr);
        if (n > 0) {
            buf[n] = '\0';
            extHandleUdpPacket(buf, myChannel);
        }
    }
    return 0;
}

static void ensureExtUdpReceiver()
{
    if (g_ExtUdpSock != INVALID_SOCKET) return;

    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    g_ExtUdpSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_ExtUdpSock == INVALID_SOCKET) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "External mouse UDP socket failed");
        return;
    }

    int port = extUdpPort();
    SOCKADDR_IN addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 只监听本机
    addr.sin_port = htons((u_short)port);
    if (bind(g_ExtUdpSock, (SOCKADDR*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "External mouse UDP bind failed on port %d (already in use by another instance?)", port);
        closesocket(g_ExtUdpSock);
        g_ExtUdpSock = INVALID_SOCKET;
        return;
    }

    g_ExtUdpRun = true;
    g_ExtUdpThread = SDL_CreateThread(extUdpReceiveThread, "ExtMouseUdp", nullptr);
    const char* channel = extUdpChannel();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "External mouse UDP receiver started on 127.0.0.1:%d channel=%s",
                port, channel != nullptr ? channel : "(any)");
}
#endif

static void ensureExtMouseTimer()
{
    if (g_ExtMouseTimer == 0) {
#ifdef _WIN32
        // 优先启动 UDP 事件驱动通道
        ensureExtUdpReceiver();
#endif
        // 文件通道保留作为回退 / 兼容旧脚本
        g_ExtMouseTimer = SDL_AddTimer(16, extMouseTimerCallback, nullptr);
        g_ExtLastX = -1;
        g_ExtLastY = -1;
        g_ExtIdleTicks = 0;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "External mouse injection timer started");
    }
}

#ifdef _WIN32
// 进程启动后延迟开启 UDP 接收线程, 不依赖 handleMouseButtonEvent() 的首次点击。
// 修复"第一次打开窗口坐标生效, 关闭重开后坐标无效": 重开后若未点击窗口内部,
// 旧版不会创建接收线程, 发到 127.0.0.1:<port> 的坐标包被系统静默丢弃。
// 延迟 300ms 是等 SDL/日志系统初始化完成, 便于在 Moonlight-*.log 中看到启动记录。
// LiSendMousePositionEvent() 在输入流未初始化时直接返回 -2, 提前监听无副作用。
static Uint32 SDLCALL extMouseDeferredStart(Uint32 interval, void* param)
{
    (void)interval;
    (void)param;
    ensureExtMouseTimer();
    return 0; // 一次性定时器, 执行后自动移除
}

namespace {
struct ExtMouseAutoStart {
    ExtMouseAutoStart() {
        if (SDL_AddTimer(300, extMouseDeferredStart, nullptr) == 0) {
            ensureExtMouseTimer(); // 定时器子系统未就绪时的兜底
        }
    }
};
static ExtMouseAutoStart g_ExtMouseAutoStart;
}
#endif
// ============================================================================
// 外部绝对坐标注入 - END
// ============================================================================

#include <Limelight.h>
#include "SDL_compat.h"
#include "streaming/streamutils.h"

void SdlInputHandler::notifyMouseLeave()
{
    if (m_NeedsManualCaptureOnLeave) {
        if (m_AbsoluteMouseMode && isCaptureActive()) {
            Uint32 mouseState = SDL_GetMouseState(nullptr, nullptr);
            for (Uint32 button = SDL_BUTTON_LEFT; button <= SDL_BUTTON_X2; button++) {
                if (mouseState & SDL_BUTTON(button)) {
                    SDL_CaptureMouse(SDL_TRUE);
                    break;
                }
            }
        }
    }
}

void SdlInputHandler::handleMouseButtonEvent(SDL_MouseButtonEvent* event)
{
    ensureExtMouseTimer();

    int button;

    if (event->which == SDL_TOUCH_MOUSEID) {
        return;
    }
    else if (!isCaptureActive()) {
        if (event->button == SDL_BUTTON_LEFT && event->state == SDL_RELEASED &&
                isMouseInVideoRegion(event->x, event->y)) {
            setCaptureActive(true);
        }
        return;
    }
    else if (m_AbsoluteMouseMode && !isMouseInVideoRegion(event->x, event->y) && event->state == SDL_PRESSED) {
        return;
    }

    switch (event->button)
    {
        case SDL_BUTTON_LEFT:
            button = BUTTON_LEFT;
            break;
        case SDL_BUTTON_MIDDLE:
            button = BUTTON_MIDDLE;
            break;
        case SDL_BUTTON_RIGHT:
            button = BUTTON_RIGHT;
            break;
        case SDL_BUTTON_X1:
            button = BUTTON_X1;
            break;
        case SDL_BUTTON_X2:
            button = BUTTON_X2;
            break;
        default:
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Unhandled button event: %d",
                        event->button);
            return;
    }

    if (m_SwapMouseButtons) {
        if (button == BUTTON_RIGHT)
            button = BUTTON_LEFT;
        else if (button == BUTTON_LEFT)
            button = BUTTON_RIGHT;
    }

    LiSendMouseButtonEvent(event->state == SDL_PRESSED ?
                               BUTTON_ACTION_PRESS :
                               BUTTON_ACTION_RELEASE,
                           button);
}

void SdlInputHandler::handleMouseMotionEvent(SDL_MouseMotionEvent* event)
{
    if (!isCaptureActive()) {
        return;
    }
    else if (event->which == SDL_TOUCH_MOUSEID) {
        return;
    }

    Sint32 x = event->x, y = event->y, xrel = event->xrel, yrel = event->yrel;
    SDL_Event nextEvent;
    while (SDL_PeepEvents(&nextEvent, 1, SDL_GETEVENT, SDL_MOUSEMOTION, SDL_MOUSEMOTION) > 0) {
        event = &nextEvent.motion;
        if (event->which != SDL_TOUCH_MOUSEID) {
            x = event->x;
            y = event->y;
            xrel += event->xrel;
            yrel += event->yrel;
        }
    }

    event = nullptr;

    if (m_AbsoluteMouseMode) {
        int windowWidth, windowHeight;
        SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);
        SDL_Rect src, dst;
        bool mouseInVideoRegion;
        src.x = src.y = 0;
        src.w = m_StreamWidth;
        src.h = m_StreamHeight;
        dst.x = dst.y = 0;
        dst.w = windowWidth;
        dst.h = windowHeight;
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);
        mouseInVideoRegion = isMouseInVideoRegion(x, y, windowWidth, windowHeight);

        x = qMin(qMax(x - dst.x, 0), dst.w);
        y = qMin(qMax(y - dst.y, 0), dst.h);

        Uint32 buttonState = SDL_GetMouseState(nullptr, nullptr);
        if (buttonState == 0) {
            if (m_PendingMouseButtonsAllUpOnVideoRegionLeave) {
                if (m_NeedsManualCaptureOnLeave) {
                    SDL_CaptureMouse(SDL_FALSE);
                }
                m_PendingMouseButtonsAllUpOnVideoRegionLeave = false;
            }
        }

        if (mouseInVideoRegion || m_MouseWasInVideoRegion || m_PendingMouseButtonsAllUpOnVideoRegionLeave) {
            LiSendMousePositionEvent((short)x, (short)y, dst.w, dst.h);
        }

        if (mouseInVideoRegion ^ m_MouseWasInVideoRegion) {
            SDL_ShowCursor((mouseInVideoRegion && m_MouseCursorCapturedVisibilityState == SDL_DISABLE) ? SDL_DISABLE : SDL_ENABLE);
            if (!mouseInVideoRegion && buttonState != 0) {
                m_PendingMouseButtonsAllUpOnVideoRegionLeave = true;
            }
        }
        m_MouseWasInVideoRegion = mouseInVideoRegion;
    }
    else {
        LiSendMouseMoveEvent(xrel, yrel);
    }
}

void SdlInputHandler::handleMouseWheelEvent(SDL_MouseWheelEvent* event)
{
    if (!isCaptureActive()) {
        return;
    }
    else if (event->which == SDL_TOUCH_MOUSEID) {
        return;
    }

    if (m_AbsoluteMouseMode) {
        int mouseX, mouseY;
        SDL_GetMouseState(&mouseX, &mouseY);
        if (!isMouseInVideoRegion(mouseX, mouseY)) {
            return;
        }
    }

#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (event->preciseY != 0.0f) {
        if (m_ReverseScrollDirection) {
            event->preciseY = -event->preciseY;
        }
#ifdef Q_OS_DARWIN
        event->preciseY = SDL_clamp(event->preciseY, -1.0f, 1.0f);
#endif
        LiSendHighResScrollEvent((short)(event->preciseY * 120));
    }
    if (event->preciseX != 0.0f) {
        if (m_ReverseScrollDirection) {
            event->preciseX = -event->preciseX;
        }
#ifdef Q_OS_DARWIN
        event->preciseX = SDL_clamp(event->preciseX, -1.0f, 1.0f);
#endif
        LiSendHighResHScrollEvent((short)(event->preciseX * 120));
    }
#else
    if (event->y != 0) {
        if (m_ReverseScrollDirection) {
            event->y = -event->y;
        }
#ifdef Q_OS_DARWIN
        event->y = SDL_clamp(event->y, -1, 1);
#endif
        LiSendScrollEvent((signed char)event->y);
    }
    if (event->x != 0) {
        if (m_ReverseScrollDirection) {
            event->x = -event->x;
        }
#ifdef Q_OS_DARWIN
        event->x = SDL_clamp(event->x, -1, 1);
#endif
        LiSendHScrollEvent((signed char)event->x);
    }
#endif
}

bool SdlInputHandler::isMouseInVideoRegion(int mouseX, int mouseY, int windowWidth, int windowHeight)
{
    SDL_Rect src, dst;

    if (windowWidth < 0 || windowHeight < 0) {
        SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);
    }

    src.x = src.y = 0;
    src.w = m_StreamWidth;
    src.h = m_StreamHeight;

    dst.x = dst.y = 0;
    dst.w = windowWidth;
    dst.h = windowHeight;

    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    return (mouseX >= dst.x && mouseX <= dst.x + dst.w) &&
           (mouseY >= dst.y && mouseY <= dst.y + dst.h);
}

void SdlInputHandler::updatePointerRegionLock()
{
    if (SDL_GetRelativeMouseMode()) {
        return;
    }

    if (!m_PointerRegionLockToggledByUser) {
        Uint32 fullscreenFlags = SDL_GetWindowFlags(m_Window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
        m_PointerRegionLockActive = (fullscreenFlags == SDL_WINDOW_FULLSCREEN) ||
                                    (fullscreenFlags != 0 && SDL_GetNumVideoDisplays() == 1);
    }

    if (isCaptureActive() && m_PointerRegionLockActive) {
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SDL_Rect src, dst;
        src.x = src.y = 0;
        src.w = m_StreamWidth;
        src.h = m_StreamHeight;
        dst.x = dst.y = 0;
        SDL_GetWindowSize(m_Window, &dst.w, &dst.h);
        StreamUtils::scaleSourceToDestinationSurface(&src, &dst);
        SDL_SetWindowMouseRect(m_Window, &dst);
#elif SDL_VERSION_ATLEAST(2, 0, 15)
        SDL_SetWindowMouseGrab(m_Window, SDL_TRUE);
#else
        SDL_SetWindowGrab(m_Window, SDL_TRUE);
#endif
    }
    else {
#if SDL_VERSION_ATLEAST(2, 0, 18)
        SDL_SetWindowMouseRect(m_Window, nullptr);
#elif SDL_VERSION_ATLEAST(2, 0, 15)
        SDL_SetWindowMouseGrab(m_Window, SDL_FALSE);
#else
        SDL_SetWindowGrab(m_Window, SDL_FALSE);
#endif
    }
}
