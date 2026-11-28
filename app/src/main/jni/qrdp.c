/*
 * qrdp.c —— FreeRDP 的 Android JNI 薄封装。
 *
 * 设计要点：
 *  - 采用 FreeRDP 官方 client API（freerdp_client_context_new），
 *    走与 xfreerdp / aFreeRDP 完全相同的连接、NLA、能力集协商路径，
 *    不再自己拼协议字节。
 *  - 画面：GDI 直接绘制到本模块 malloc 的 BGRA32 缓冲区（零拷贝），
 *    每帧结束（EndPaint）只把脏矩形复制进 Java 的 Bitmap。
 *  - 线程：连接与事件循环跑在独立的 pthread 里，Java 侧轮询状态位，
 *    不做任何 JNI 回调，避免线程与生命周期问题。
 */
#include <jni.h>
#include <android/bitmap.h>
#include <android/log.h>

/* 注意：本机平板默认把 INFO 级日志过滤掉了，所以诊断信息统一走 WARN。 */
#define QLOGE(...) __android_log_print(ANDROID_LOG_ERROR, "qrdp", __VA_ARGS__)
#define QLOGI(...) __android_log_print(ANDROID_LOG_WARN, "qrdp", __VA_ARGS__)

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <freerdp/freerdp.h>
#include <freerdp/constants.h>
#include <freerdp/graphics.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/input.h>
#include <freerdp/update.h>
#include <freerdp/client.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/disp.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/disp.h>
#include <freerdp/log.h>

#include <winpr/synch.h>
#include <winpr/collections.h>
#include <winpr/thread.h>
#include <winpr/wlog.h>

#define TAG "qrdp"

/* 会话状态 */
#define ST_INIT 0
#define ST_CONNECTING 1
#define ST_CONNECTED 2
#define ST_CLOSED 3
#define ST_ERROR 4

typedef struct qrdp_s qrdp_t;

/* 扩展的 rdpContext：第一个成员必须是 rdpContext。 */
typedef struct
{
	rdpContext _p;
	qrdp_t* owner;
} qrdpContext;

struct qrdp_s
{
	rdpContext* context;
	freerdp* instance;

	JavaVM* vm;
	JNIEnv* env; /* 连接线程的 JNI 环境 */
	jobject bitmap; /* 全局引用 */

	BYTE* fb; /* GDI 直接绘制的缓冲区 */
	UINT32 stride;
	int width;
	int height;
	int scale;                  /* Java 请求的远端缩放百分比 */
	DispClientContext* disp;     /* MS-RDPEDISP 通道接口，由 ChannelConnected 事件注入 */
	volatile int dispSent;

	int bmpWidth;
	int bmpHeight;

	volatile int state;
	volatile int frameSeq;
	volatile int stop;
	volatile int attached;   /* bitmap 是否已绑定 */
	volatile int jni_attached; /* 连接线程是否已 attach JVM */

	/* 远端鼠标指针形状：FreeRDP 线程写，Java 轮询读，独立锁避免撕裂。 */
	pthread_mutex_t pointerLock;
	volatile int pointerSeq;
	int pointerValid;
	int pointerWidth;
	int pointerHeight;
	int pointerHotX;
	int pointerHotY;
	UINT32* pointerArgb;

	char errmsg[512];

	char* user;
	char* domain;
	char* password;

	pthread_t thread;
	int threadStarted;
	pthread_mutex_t lock;
};

static void qrdp_set_error(qrdp_t* q, const char* msg)
{
	if (!q)
		return;
	pthread_mutex_lock(&q->lock);
	snprintf(q->errmsg, sizeof(q->errmsg), "%s", msg ? msg : "");
	pthread_mutex_unlock(&q->lock);
}

static void qrdp_set_error_code(qrdp_t* q, const char* prefix, UINT32 code)
{
	char buf[512];
	snprintf(buf, sizeof(buf), "%s (0x%08X)", prefix ? prefix : "错误", code);
	qrdp_set_error(q, buf);
}

/* 把关心的 FreeRDP 日志标签打到 logcat，便于定位连接失败的具体协议阶段。 */
static void qrdp_enable_debug_logs(void)
{
	static const char* tags[] = {
		"com.freerdp.core",        "com.freerdp.core.rdp",     "com.freerdp.core.nego",
		"com.freerdp.core.mcs",    "com.freerdp.core.security", "com.freerdp.core.connection",
		"com.freerdp.core.transport", "com.freerdp.core.license", "com.freerdp.core.activation",
		"com.freerdp.core.capabilities", "com.freerdp.core.codecs", "com.winpr.sspi",
	};
	size_t i;
	for (i = 0; i < sizeof(tags) / sizeof(tags[0]); i++)
		WLog_SetLogLevel(WLog_Get(tags[i]), WLOG_DEBUG);
}


/* ------------------------------------------------------------------ */
/* 画面回调                                                            */
/* ------------------------------------------------------------------ */

static BOOL qrdp_begin_paint(rdpContext* context)
{
	WINPR_UNUSED(context);
	return TRUE;
}

/* 把一片矩形从 GDI 缓冲区复制到 Java Bitmap 的像素区。 */
static void qrdp_blit(qrdp_t* q, BYTE* dst, int dstStride, int l, int t, int r, int b)
{
	if (l < 0)
		l = 0;
	if (t < 0)
		t = 0;
	if (r > q->width)
		r = q->width;
	if (b > q->height)
		b = q->height;
	if (r <= l || b <= t)
		return;

	const int rowBytes = (r - l) * 4;
	const int srcStride = (int)q->stride;
	for (int y = t; y < b; y++)
	{
		const BYTE* s = q->fb + (size_t)y * srcStride + (size_t)l * 4;
		BYTE* d = dst + (size_t)y * dstStride + (size_t)l * 4;
		memcpy(d, s, (size_t)rowBytes);
	}
}

static BOOL qrdp_end_paint(rdpContext* context)
{
	qrdpContext* qc = (qrdpContext*)context;
	qrdp_t* q = qc ? qc->owner : NULL;
	rdpGdi* gdi = context->gdi;

	if (!q || !gdi || !gdi->primary || !q->fb)
		return TRUE;

	if (!q->bitmap || !q->attached)
	{
		q->frameSeq++;
		return TRUE;
	}

	JNIEnv* env = q->env;
	if (!env)
	{
		QLOGE("end_paint: env 为空 (jni_attached=%d)", (int)q->jni_attached);
		return TRUE;
	}

	AndroidBitmapInfo info;
	if (AndroidBitmap_getInfo(env, q->bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS)
	{
		QLOGE("end_paint: getInfo 失败");
		return TRUE;
	}

	void* pixels = NULL;
	if (AndroidBitmap_lockPixels(env, q->bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS)
	{
		QLOGE("end_paint: lockPixels 失败");
		return TRUE;
	}

	/* 全屏 blit：GDI 已把内容画进 q->fb，直接整块复制到 Bitmap */
	{
		int copyH = q->height < (int)info.height ? q->height : (int)info.height;
		int copyW = q->width < (int)info.width ? q->width : (int)info.width;
		int srcStride = (int)q->stride;
		int dstStride = (int)info.stride;
		for (int y = 0; y < copyH; y++)
		{
			memcpy((BYTE*)pixels + (size_t)y * dstStride,
			       q->fb + (size_t)y * srcStride,
			       (size_t)copyW * 4);
		}
	}

	AndroidBitmap_unlockPixels(env, q->bitmap);

	q->frameSeq++;
	if (q->frameSeq <= 5 || q->frameSeq % 100 == 0)
	{
		/* 抽样打日志：前 5 帧 + 每 100 帧 */
		unsigned char* fb = q->fb;
		QLOGE("end_paint #%d fb[0..3]=%02X%02X%02X%02X bmp=%dx%d fb=%dx%d",
		      q->frameSeq, fb[0], fb[1], fb[2], fb[3],
		      q->bmpWidth, q->bmpHeight, q->width, q->height);
	}
	return TRUE;
}

static BOOL qrdp_play_sound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(play_sound);
	return TRUE;
}

/* ------------------------------------------------------------------ */
/* 客户端回调                                                          */
/* ------------------------------------------------------------------ */

/*
 * 远端 Windows 的「缩放与布局」由 MS-RDPEDISP 通道的 Monitor Layout PDU 决定：
 * 建链期 Client Core Data 里的 desktopScaleFactor 只是初始声明，Win10 常常忽略。
 * 通道连接后（或 post_connect 完成后，取较晚者）带 DesktopScaleFactor 发一次布局，
 * 服务端据此设置会话 DPI。100% 不发送，保持与旧版一致的建链行为。
 */
static void qrdp_try_send_scale(qrdp_t* q)
{
	DISPLAY_CONTROL_MONITOR_LAYOUT layout;
	UINT rc;
	if (!q || q->dispSent || !q->disp || !q->disp->SendMonitorLayout)
		return;
	if (q->width <= 0 || q->height <= 0 || q->scale <= 100)
		return;
	q->dispSent = 1;
	memset(&layout, 0, sizeof(layout));
	layout.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
	layout.Left = 0;
	layout.Top = 0;
	layout.Width = (UINT32)q->width;
	layout.Height = (UINT32)q->height;
	layout.PhysicalWidth = (UINT32)(q->width * 25.4 / 75);
	layout.PhysicalHeight = (UINT32)(q->height * 25.4 / 75);
	layout.Orientation = ORIENTATION_LANDSCAPE;
	layout.DesktopScaleFactor = (UINT32)q->scale;
	layout.DeviceScaleFactor = 100;
	rc = q->disp->SendMonitorLayout(q->disp, 1, &layout);
	QLOGI("disp 缩放 %d%% 桌面 %dx%d -> rc=%u", q->scale, q->width, q->height,
	      (unsigned)rc);
}

static void qrdp_on_channel_connected(void* context, ChannelConnectedEventArgs* e)
{
	qrdpContext* qc = (qrdpContext*)context;
	if (!qc || !qc->owner || !e || !e->name)
		return;
	if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
	{
		qc->owner->disp = (DispClientContext*)e->pInterface;
		QLOGI("disp 通道已连接");
		qrdp_try_send_scale(qc->owner);
	}
}

/* ------------------------------------------------------------------ */
/* 远端鼠标指针形状                                                    */
/* ------------------------------------------------------------------ */

/**
 * 把 RDP 的 AND/XOR 掩码解成 Android 可直接建 PointerIcon 的 ARGB 像素。
 *
 * 语义对齐 FreeRDP 的 freerdp_image_copy_from_pointer_data：
 *   - 单色（xorBpp == 1）：AND=0 才可见（XOR=0 黑、XOR=1 白），AND=1 透明；掩码自上而下，不翻转。
 *   - 彩色（24/32bpp）：掩码自下而上存放，需垂直翻转；AND=1 表示黑/白像素要做透明/反色处理。
 *   - 两种掩码的行步长都是 2 字节对齐（(w+7)/8 后补偶数），不是 4 字节对齐。
 *   - 例外：Win50 记事本 I 型光标为 1bpp 且 AND 掩码整片 0xFF，形状只写在 XOR 里，
 *     按标准语义会全透明；检测 AND 全 1 时直接用 XOR 位画黑，保证远程形态不丢失。
 */
static UINT32* qrdp_pointer_decode(const rdpPointer* p, int* outW, int* outH)
{
	if (!p || !p->xorMaskData)
		return NULL;

	int w = (int)p->width;
	int h = (int)p->height;
	if (w <= 0 || h <= 0 || w > 256 || h > 256)
		return NULL;

	int bpp = (int)p->xorBpp;
	if (bpp != 1 && bpp != 24 && bpp != 32)
		bpp = 24;

	const int mono = (bpp == 1);
	/* 单色指针的掩码不翻转；彩色指针的掩码自下而上存放，需要翻转。 */
	const int vflip = !mono;

	UINT32* out = (UINT32*)calloc((size_t)w * (size_t)h, sizeof(UINT32));
	if (!out)
		return NULL;

	size_t xorStride;
	if (mono)
		xorStride = (size_t)((w + 7) / 8);
	else
		xorStride = (size_t)w * (size_t)(bpp / 8);
	if (xorStride % 2)
		xorStride++;

	size_t andStride = (size_t)((w + 7) / 8);
	if (andStride % 2)
		andStride++;

	const BYTE* andBase = p->andMaskData;

	/*
	 * 某些服务端（Win50 记事本的 I 型文本光标）下发的 1bpp 指针 AND 掩码整片 0xFF，
	 * 但形状完整写在 XOR 掩码里。按 FreeRDP 标准语义 AND=1 表示透明，会把整枚
	 * 光标解成全透明、退回 Android 系统箭头，表现为「记事本里指针和系统不一致」。
	 * 检测到 AND 全 1 时改用 XOR 位直接决定形状：XOR=1 画黑（与 Windows 默认
	 * I-beam 一致），XOR=0 透明。其余 1bpp / 24 / 32bpp 指针维持原有语义。
	 */
	int andAllOne = 0;
	if (andBase)
	{
		andAllOne = 1;
		for (size_t i = 0; i < andStride * (size_t)h; i++)
		{
			if (andBase[i] != 0xFF)
			{
				andAllOne = 0;
				break;
			}
		}
	}

	for (int y = 0; y < h; y++)
	{
		int sy = vflip ? (h - 1 - y) : y;
		const BYTE* xrow = p->xorMaskData + (size_t)sy * xorStride;
		const BYTE* arow = andBase ? andBase + (size_t)sy * andStride : NULL;

		for (int x = 0; x < w; x++)
		{
			int andBit = arow ? ((arow[x >> 3] >> (7 - (x & 7))) & 1) : 0;
			UINT32 pixel = 0;

			if (mono)
			{
				int xorBit = (xrow[x >> 3] >> (7 - (x & 7))) & 1;
				if (andAllOne)
					pixel = xorBit ? 0xFF000000 : 0x00000000; /* AND 全 1：XOR 位即形状，画黑 */
				else if (!andBit)
					pixel = xorBit ? 0xFFFFFFFF : 0xFF000000; /* AND=0：XOR=1 白、0 黑 */
				else
					pixel = 0x00000000; /* AND=1：透明（XOR=1 的反色无底色可依，按透明处理） */
			}
			else
			{
				UINT32 r, g, b, a = 0xFF;
				if (bpp == 24)
				{
					b = xrow[x * 3 + 0];
					g = xrow[x * 3 + 1];
					r = xrow[x * 3 + 2];
				}
				else
				{
					b = xrow[x * 4 + 0];
					g = xrow[x * 4 + 1];
					r = xrow[x * 4 + 2];
					a = xrow[x * 4 + 3];
					/* 个别服务端 32bpp 指针 alpha 恒为 0，直接采用会导致整张图不可见。 */
					if (a == 0)
						a = 0xFF;
				}

				if (andBit && r == 0 && g == 0 && b == 0)
					pixel = 0x00000000; /* AND=1 且 XOR 黑：透明 */
				else if (andBit && r == 0xFF && g == 0xFF && b == 0xFF)
					pixel = 0x00000000; /* AND=1 且 XOR 白：反色，按透明处理 */
				else
					pixel = (a << 24) | (r << 16) | (g << 8) | b;
			}

			out[(size_t)y * (size_t)w + (size_t)x] = pixel;
		}
	}

	int visible = 0;
	for (int i = 0; i < w * h; i++)
		if (((out[i] >> 24) & 0xFF) != 0)
			visible++;

	/*
	 * 24/32bpp 指针里 AND 全 1 + XOR 纯白是 RDP 的「反色光标」表示：Windows 客户端
	 * 会把白色像素按背景反色绘制（白底上呈黑色）。原逻辑把白色当透明丢弃，
	 * OMC-215 记事本的白色 I 型光标因此整张图消失、回退成 Android 系统箭头。
	 * 这里在白底场景用黑色近似反色结果。
	 */
	if (!mono && visible == 0 && andAllOne)
	{
		visible = 0;
		for (int y = 0; y < h; y++)
		{
			int sy = vflip ? (h - 1 - y) : y;
			const BYTE* xrow = p->xorMaskData + (size_t)sy * xorStride;
			for (int x = 0; x < w; x++)
			{
				UINT32 r, g, b, pixel;
				if (bpp == 24)
				{
					b = xrow[x * 3 + 0];
					g = xrow[x * 3 + 1];
					r = xrow[x * 3 + 2];
				}
				else
				{
					b = xrow[x * 4 + 0];
					g = xrow[x * 4 + 1];
					r = xrow[x * 4 + 2];
				}
				if (!r && !g && !b)
					pixel = 0;
				else if (r == 0xFF && g == 0xFF && b == 0xFF)
					pixel = 0xFF000000; /* 反色：白底上取黑 */
				else
					pixel = (0xFFU << 24) | (r << 16) | (g << 8) | b;
				out[(size_t)y * (size_t)w + (size_t)x] = pixel;
				if (pixel)
					visible++;
			}
		}
	}

	*outW = w;
	*outH = h;
	return out;
}

static void qrdp_pointer_store(qrdp_t* q, int valid, const rdpPointer* p)
{
	if (!q)
		return;

	UINT32* argb = NULL;
	int w = 0;
	int h = 0;
	if (valid && p)
	{
		argb = qrdp_pointer_decode(p, &w, &h);
		if (!argb)
			valid = 0;
	}

	pthread_mutex_lock(&q->pointerLock);
	free(q->pointerArgb);
	q->pointerArgb = argb;
	q->pointerValid = valid;
	q->pointerWidth = w;
	q->pointerHeight = h;
	q->pointerHotX = p ? (int)p->xPos : 0;
	q->pointerHotY = p ? (int)p->yPos : 0;
	q->pointerSeq++;
	pthread_mutex_unlock(&q->pointerLock);
}

static BOOL qrdp_pointer_new(rdpContext* context, rdpPointer* pointer)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(pointer);
	return TRUE;
}

static void qrdp_pointer_free(rdpContext* context, rdpPointer* pointer)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(pointer);
}

static BOOL qrdp_pointer_set(rdpContext* context, const rdpPointer* pointer)
{
	qrdpContext* qc = (qrdpContext*)context;
	qrdp_pointer_store(qc ? qc->owner : NULL, 1, pointer);
	return TRUE;
}

static BOOL qrdp_pointer_set_null(rdpContext* context)
{
	qrdpContext* qc = (qrdpContext*)context;
	qrdp_pointer_store(qc ? qc->owner : NULL, 0, NULL);
	return TRUE;
}

static BOOL qrdp_pointer_set_default(rdpContext* context)
{
	qrdpContext* qc = (qrdpContext*)context;
	qrdp_pointer_store(qc ? qc->owner : NULL, 0, NULL);
	return TRUE;
}

static BOOL qrdp_pointer_set_position(rdpContext* context, UINT32 x, UINT32 y)
{
	/* 系统光标位置由平板外接鼠标自己管理，服务端坐标不影响图标形状。 */
	WINPR_UNUSED(context);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	return TRUE;
}

static void qrdp_register_pointer(rdpContext* context)
{
	rdpPointer proto;

	if (!context || !context->graphics || !context->graphics->Pointer_Prototype)
		return;

	memset(&proto, 0, sizeof(proto));
	proto.size = sizeof(rdpPointer);
	proto.New = qrdp_pointer_new;
	proto.Free = qrdp_pointer_free;
	proto.Set = qrdp_pointer_set;
	proto.SetNull = qrdp_pointer_set_null;
	proto.SetDefault = qrdp_pointer_set_default;
	proto.SetPosition = qrdp_pointer_set_position;
	graphics_register_pointer(context->graphics, &proto);
}

static BOOL qrdp_pre_connect(freerdp* instance)
{
	QLOGE("pre_connect: RedirectClipboard=%d",
	      (int)freerdp_settings_get_bool(instance->context->settings, FreeRDP_RedirectClipboard));
	PubSub_SubscribeChannelConnected(instance->context->pubSub, qrdp_on_channel_connected);
	if (!freerdp_client_load_addins(instance->context->channels, instance->context->settings))
	{
		WLog_ERR(TAG, "加载通道插件失败");
		return FALSE;
	}
	return TRUE;
}

static BOOL qrdp_post_connect(freerdp* instance)
{
	qrdpContext* qc = (qrdpContext*)instance->context;
	qrdp_t* q = qc->owner;

	rdpSettings* settings = instance->context->settings;
	q->width = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
	q->height = (int)freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
	q->stride = (UINT32)q->width * 4;

	free(q->fb);
	q->fb = (BYTE*)malloc((size_t)q->stride * (size_t)q->height);
	if (!q->fb)
	{
		qrdp_set_error(q, "分配帧缓冲失败");
		return FALSE;
	}
	memset(q->fb, 0, (size_t)q->stride * (size_t)q->height);

	/* RGBA32 内存序 = R,G,B,A，与 Android Bitmap(ARGB_8888) 的内存序一致，
	 * end_paint 直拷即可；用 BGRA32 会导致 R/B 互换（蓝色变桔色）。 */
	if (!gdi_init_ex(instance, PIXEL_FORMAT_RGBA32, q->stride, q->fb, NULL))
	{
		qrdp_set_error(q, "初始化 GDI 失败");
		return FALSE;
	}

	instance->context->update->BeginPaint = qrdp_begin_paint;
	instance->context->update->EndPaint = qrdp_end_paint;
	instance->context->update->PlaySound = qrdp_play_sound;

	/* 接管远端指针形状：服务端切到窗口边缘的左右箭头时，本地系统光标要跟着变。 */
	qrdp_register_pointer(instance->context);

	/* disp 通道可能早于 post_connect 连上，这里再补一次，保证宽高已就绪 */
	qrdp_try_send_scale(q);

	return TRUE;
}

static void qrdp_post_disconnect(freerdp* instance)
{
	qrdpContext* qc;
	if (!instance || !instance->context)
		return;
	qc = (qrdpContext*)instance->context;
	WINPR_UNUSED(qc);

	gdi_free(instance);
}

static BOOL qrdp_authenticate(freerdp* instance, char** username, char** password, char** domain)
{
	qrdpContext* qc = (qrdpContext*)instance->context;
	qrdp_t* q = qc ? qc->owner : NULL;
	if (!q)
		return FALSE;

	if (q->user)
		*username = _strdup(q->user);
	if (q->password)
		*password = _strdup(q->password);
	if (q->domain)
		*domain = _strdup(q->domain);
	return TRUE;
}

/* 自签证书一律接受（与应用内其它 RDP 客户端行为一致）。 */
static int qrdp_verify_certificate(freerdp* instance, const char* host, UINT16 port,
                                   const char* common_name, const char* subject,
                                   const char* issuer, const char* fingerprint, DWORD flags)
{
	WINPR_UNUSED(instance);
	WINPR_UNUSED(port);
	WINPR_UNUSED(common_name);
	WINPR_UNUSED(subject);
	WINPR_UNUSED(issuer);
	WINPR_UNUSED(fingerprint);
	WINPR_UNUSED(flags);
	WLog_INFO(TAG, "接受服务器证书: %s", host ? host : "?");
	return 1; /* 1 = 接受并继续 */
}

static int qrdp_logon_error_info(freerdp* instance, UINT32 data, UINT32 type)
{
	qrdpContext* qc = (qrdpContext*)instance->context;
	qrdp_t* q = qc ? qc->owner : NULL;
	const char* str_data = freerdp_get_logon_error_info_data(data);
	const char* str_type = freerdp_get_logon_error_info_type(type);
	char buf[512];

	WLog_ERR(TAG, "登录错误: %s [%s]", str_data ? str_data : "?", str_type ? str_type : "?");
	snprintf(buf, sizeof(buf), "登录失败：%s", str_type ? str_type : (str_data ? str_data : "未知"));
	qrdp_set_error(q, buf);
	return 1;
}

static BOOL qrdp_client_new(freerdp* instance, rdpContext* context)
{
	if (!instance || !context)
		return FALSE;

	instance->PreConnect = qrdp_pre_connect;
	instance->PostConnect = qrdp_post_connect;
	instance->PostDisconnect = qrdp_post_disconnect;
	instance->Authenticate = qrdp_authenticate;
	instance->VerifyCertificateEx = qrdp_verify_certificate;
	instance->VerifyChangedCertificateEx = qrdp_verify_certificate;
	instance->LogonErrorInfo = qrdp_logon_error_info;
	return TRUE;
}

static void qrdp_client_free(freerdp* instance, rdpContext* context)
{
	WINPR_UNUSED(instance);
	WINPR_UNUSED(context);
}

static int qrdp_client_start(rdpContext* context)
{
	WINPR_UNUSED(context);
	return 0;
}

static int qrdp_client_stop(rdpContext* context)
{
	WINPR_UNUSED(context);
	return 0;
}

static BOOL qrdp_context_new_cb(freerdp* instance, rdpContext* context)
{
	return qrdp_client_new(instance, context);
}

static void qrdp_context_free_cb(freerdp* instance, rdpContext* context)
{
	qrdp_client_free(instance, context);
}

/*
 * 按 freerdp_client_context_new 的内部步骤自己建上下文。
 * 官方封装在失败时不返回任何细节，这里逐步打日志，失败环节一目了然。
 */
static rdpContext* qrdp_context_create(RDP_CLIENT_ENTRY_POINTS* pp)
{
	freerdp* instance;
	rdpContext* context;

	if (!pp)
		return NULL;

	instance = freerdp_new();
	if (!instance)
	{
		QLOGE("freerdp_new 失败");
		return NULL;
	}

	/* FreeRDP 3.x: settings 通过 freerdp_context_new_ex 传入，不再写 instance->settings。 */
	instance->ContextSize = pp->ContextSize;
	instance->ContextNew = qrdp_context_new_cb;
	instance->ContextFree = qrdp_context_free_cb;

	instance->pClientEntryPoints = (RDP_CLIENT_ENTRY_POINTS*)malloc(pp->Size);
	if (!instance->pClientEntryPoints)
	{
		QLOGE("分配 entry points 失败 size=%u", (unsigned)pp->Size);
		freerdp_free(instance);
		return NULL;
	}
	CopyMemory(instance->pClientEntryPoints, pp, pp->Size);

	if (!freerdp_context_new_ex(instance, pp->settings))
	{
		QLOGE("freerdp_context_new_ex 失败 ctxSize=%u", (unsigned)pp->ContextSize);
		free(instance->pClientEntryPoints);
		freerdp_free(instance);
		return NULL;
	}
	QLOGI("freerdp_context_new 成功 ctx=%p settings=%p", (void*)instance->context,
	      (void*)pp->settings);

	if (freerdp_register_addin_provider(freerdp_channels_load_static_addin_entry, 0) != CHANNEL_RC_OK)
	{
		QLOGE("注册 addin provider 失败");
		freerdp_context_free(instance);
		free(instance->pClientEntryPoints);
		freerdp_free(instance);
		return NULL;
	}

	context = instance->context;
	context->instance = instance;
	return context;
}

static int RdpClientEntry(RDP_CLIENT_ENTRY_POINTS* pEntryPoints)
{
	ZeroMemory(pEntryPoints, sizeof(RDP_CLIENT_ENTRY_POINTS));
	pEntryPoints->Version = RDP_CLIENT_INTERFACE_VERSION;
	pEntryPoints->Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	pEntryPoints->ContextSize = sizeof(qrdpContext);
	pEntryPoints->ClientNew = qrdp_client_new;
	pEntryPoints->ClientFree = qrdp_client_free;
	pEntryPoints->ClientStart = qrdp_client_start;
	pEntryPoints->ClientStop = qrdp_client_stop;
	return 0;
}

/* ------------------------------------------------------------------ */
/* 连接线程                                                            */
/* ------------------------------------------------------------------ */

static void* qrdp_thread(void* arg)
{
	qrdp_t* q = (qrdp_t*)arg;
	HANDLE handles[64];

	JNIEnv* env = NULL;
	if ((*q->vm)->AttachCurrentThread(q->vm, &env, NULL) == JNI_OK)
	{
		q->env = env;
		q->jni_attached = 1;
		QLOGE("线程已 attach env=%p", (void*)env);
	}
	else
	{
		QLOGE("AttachCurrentThread 失败");
	}

	q->state = ST_CONNECTING;
	QLOGI("开始连接 %s", "");
	WLog_INFO(TAG, "开始连接...");

	if (!freerdp_connect(q->instance))
	{
		UINT32 code = freerdp_get_last_error(q->context);
		QLOGE("连接失败 0x%08X", code);
		WLog_ERR(TAG, "连接失败 0x%08X", code);
		pthread_mutex_lock(&q->lock);
		if (q->errmsg[0] == '\0')
		{
			pthread_mutex_unlock(&q->lock);
			qrdp_set_error_code(q, "连接失败", code);
		}
		else
		{
			pthread_mutex_unlock(&q->lock);
		}
		q->state = ST_ERROR;
		goto out;
	}

	q->state = ST_CONNECTED;
	QLOGI("已连接 桌面 %dx%d", q->width, q->height);
	WLog_INFO(TAG, "已连接，桌面 %dx%d", q->width, q->height);

	while (!q->stop && !freerdp_shall_disconnect(q->instance))
	{
		DWORD nCount = freerdp_get_event_handles(q->context, &handles[0], 64);
		if (nCount == 0)
		{
			WLog_ERR(TAG, "获取事件句柄失败");
			break;
		}

		DWORD status = WaitForMultipleObjects(nCount, handles, FALSE, 100);
		if (status == WAIT_FAILED)
			break;

		if (!freerdp_check_event_handles(q->context))
		{
			UINT32 code = freerdp_get_last_error(q->context);
			if (code != FREERDP_ERROR_SUCCESS)
				qrdp_set_error_code(q, "会话中断", code);
			break;
		}
	}

	freerdp_disconnect(q->instance);

out:
	if (q->jni_attached)
	{
		(*q->vm)->DetachCurrentThread(q->vm);
		q->jni_attached = 0;
		q->env = NULL;
	}
	if (q->state != ST_ERROR)
		q->state = ST_CLOSED;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* JNI 接口                                                            */
/* ------------------------------------------------------------------ */

static void qrdp_destroy(qrdp_t* q)
{
	if (!q)
		return;

	if (q->threadStarted)
	{
		q->stop = 1;
		if (q->instance && q->state == ST_CONNECTING)
			freerdp_abort_connect(q->instance);
		pthread_join(q->thread, NULL);
		q->threadStarted = 0;
	}

	if (q->context)
		freerdp_client_context_free(q->context);

	JNIEnv* env = NULL;
	if (q->vm && q->bitmap &&
	    (*q->vm)->GetEnv(q->vm, (void**)&env, JNI_VERSION_1_6) == JNI_OK)
	{
		(*env)->DeleteGlobalRef(env, q->bitmap);
	}

	free(q->fb);
	free(q->pointerArgb);
	free(q->user);
	free(q->domain);
	free(q->password);
	pthread_mutex_destroy(&q->pointerLock);
	pthread_mutex_destroy(&q->lock);
	free(q);
}

static jstring qrdp_new_string(JNIEnv* env, const char* s)
{
	return (*env)->NewStringUTF(env, s ? s : "");
}

JNIEXPORT jlong JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeCreate(JNIEnv* env, jclass cls, jobject vmObj)
{
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)calloc(1, sizeof(qrdp_t));
	if (!q)
		return 0;

	pthread_mutex_init(&q->lock, NULL);
	pthread_mutex_init(&q->pointerLock, NULL);
	q->state = ST_INIT;
	(*env)->GetJavaVM(env, &q->vm);

	/*
	 * winpr 在 ANDROID 下的 console appender 直接调用 __android_log_print，
	 * 这里把根日志级别调到 DEBUG，FreeRDP 的协议日志就会出现在 logcat 里。
	 * 必须在任何 WLog_GetLog 之前设置（根 logger 只在第一次创建时读环境变量）。
	 */
	setenv("WLOG_LEVEL", "DEBUG", 0);

	/* 环境变量不一定生效（根 logger 可能已被创建），这里逐个打开关心的日志标签 */
	qrdp_enable_debug_logs();

	WINPR_UNUSED(vmObj);
	return (jlong)(intptr_t)q;
}

JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeSetBitmap(JNIEnv* env, jclass cls, jlong h,
                                                            jobject bitmap)
{
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q)
		return;

	if (q->bitmap)
	{
		(*env)->DeleteGlobalRef(env, q->bitmap);
		q->bitmap = NULL;
	}
	q->attached = 0;

	if (!bitmap)
		return;

	AndroidBitmapInfo info;
	if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS)
		return;

	q->bitmap = (*env)->NewGlobalRef(env, bitmap);
	q->bmpWidth = (int)info.width;
	q->bmpHeight = (int)info.height;
	q->attached = 1;
	/* 触发一次全屏重绘 */
	q->frameSeq++;
}

/*
 * 建立上下文并完成参数配置。返回 0 表示成功，非 0 为失败。
 */
JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeInit(JNIEnv* env, jclass cls, jlong h,
                                                       jstring host, jint port, jstring user,
                                                       jstring domain, jstring password, jint width,
                                                       jint height, jint bpp, jint scale,
                                                       jint perf, jint security)
{
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q)
		return -1;

	const char* cHost = (*env)->GetStringUTFChars(env, host, NULL);
	const char* cUser = (*env)->GetStringUTFChars(env, user, NULL);
	const char* cDomain = (*env)->GetStringUTFChars(env, domain, NULL);
	const char* cPass = (*env)->GetStringUTFChars(env, password, NULL);

	q->user = _strdup(cUser ? cUser : "");
	q->domain = _strdup(cDomain ? cDomain : "");
	q->password = _strdup(cPass ? cPass : "");

	char target[320];
	char szW[16], szH[16], szBpp[16], szScale[24];
	snprintf(target, sizeof(target), "/v:%s:%d", cHost ? cHost : "", (int)port);
	snprintf(szW, sizeof(szW), "/w:%d", (int)width);
	snprintf(szH, sizeof(szH), "/h:%d", (int)height);
	snprintf(szBpp, sizeof(szBpp), "/bpp:%d", (int)bpp);
	snprintf(szScale, sizeof(szScale), "/scale-desktop:%d", (int)scale);

	/*
	 * security: 0 = 强制传统 RDP 加密（老服务器），其它 = 交给服务器协商。
	 * 不强推 NLA —— 有的服务器只允许 RDP 安全层，强推会直接回
	 * SSL_NOT_ALLOWED_BY_SERVER；协商模式会按服务器能力自动选择 NLA/TLS/RDP。
	 */
	const char* secOpt = (security == 0) ? "/sec:rdp" : NULL;

	char* argv[24];
	int argc = 0;
	argv[argc++] = (char*)"qrdp";
	argv[argc++] = target;
	if (secOpt)
		argv[argc++] = (char*)secOpt;
	argv[argc++] = (char*)"/cert:ignore";
	argv[argc++] = (char*)"/network:auto";
	argv[argc++] = (char*)"/audio-mode:2"; /* 不拉音频 */
	/* 剪贴板通道需要前端注入 custom 回调，未实现前禁用，
	 * 否则 cliprdr 能力协商失败(1359)会拖断整个会话 */
	argv[argc++] = szW;
	argv[argc++] = szH;
	argv[argc++] = szBpp;
	/* 100% 时不追加参数，保持与旧版完全一致的建链报文；>100% 才声明缩放。
	 * desktopScaleFactor 在建链期通过 GCC Client Core Data 发送，改档位必须重连。 */
	if (scale > 100 && scale <= 500)
		argv[argc++] = szScale;
	argv[argc++] = (char*)"/t:RemoteDeskQR";

	QLOGI("连接目标 %s:%d 用户 %s 域 %s 尺寸 %dx%d 缩放 %d%% 体验 0x%02x",
	      cHost ? cHost : "?", (int)port, cUser ? cUser : "?", cDomain ? cDomain : "?",
	      (int)width, (int)height, (int)scale, (unsigned)perf);

	RDP_CLIENT_ENTRY_POINTS entryPoints;
	RdpClientEntry(&entryPoints);

	QLOGI("entry: size=%u ctxSize=%u version=%u",
	      (unsigned)entryPoints.Size, (unsigned)entryPoints.ContextSize,
	      (unsigned)entryPoints.Version);

	rdpContext* context = qrdp_context_create(&entryPoints);
	if (!context)
	{
		QLOGE("创建 RDP 上下文失败");
		qrdp_set_error(q, "创建 RDP 上下文失败");
		goto fail;
	}

	q->context = context;
	q->instance = context->instance;
	((qrdpContext*)context)->owner = q;

	DWORD status = freerdp_client_settings_parse_command_line(context->settings, argc, argv, FALSE);
	if (status)
	{
		freerdp_client_settings_command_line_status_print(context->settings, status, argc, argv);
		qrdp_set_error(q, "解析连接参数失败");
		goto fail;
	}

	/* 凭据直接写进 settings，避免控制台交互 */
	if (context->settings)
	{
		rdpSettings* s = context->settings;
		/*
		 * 「高级 → 桌面体验」六项：配置页保存的布尔值此前从未下发到 FreeRDP，
		 * 所以取消「显示窗口拖动内容」等开关在远端完全没有效果。
		 * FreeRDP 写 Client Info PDU 时会由这六个字段重算 PerformanceFlags，
		 * 因此必须设置字段本身（而不只是 flags 位）。
		 */
		s->DisableWallpaper = !(perf & 0x01);
		s->AllowFontSmoothing = (perf & 0x02) != 0;
		s->AllowDesktopComposition = (perf & 0x04) != 0;
		s->DisableFullWindowDrag = !(perf & 0x08);
		s->DisableMenuAnims = !(perf & 0x10);
		s->DisableThemes = !(perf & 0x20);
		freerdp_performance_flags_make(s);
		/* 启用 MS-RDPEDISP：会话内通过 Monitor Layout PDU 调整远端 DPI 缩放 */
		s->SupportDisplayControl = TRUE;
		s->SupportMonitorLayoutPdu = TRUE;
		q->scale = (int)scale;
		q->disp = NULL;
		q->dispSent = 0;
		if (q->user && q->user[0])
		{
			freerdp_settings_set_string(s, FreeRDP_Username, q->user);
			s->Username[0] = '\0';
			freerdp_settings_set_string(s, FreeRDP_Username, q->user);
		}
		if (q->domain)
			freerdp_settings_set_string(s, FreeRDP_Domain, q->domain);
		if (q->password)
			freerdp_settings_set_string(s, FreeRDP_Password, q->password);
	}

	/*
	 * 关掉 GFX 管线：H.264 解码需要额外依赖，而本项目只需要基础位图通道。
	 * 关掉桌面缩放：应用以固定分辨率渲染，尺寸变化时由上层重连。
	 */
	{
		rdpSettings* s = context->settings;
		s->SupportGraphicsPipeline = FALSE;
		s->GfxH264 = FALSE;
		s->GfxAVC444 = FALSE;
		s->DesktopResize = FALSE;
		s->RedirectClipboard = FALSE;
		s->FastPathInput = TRUE;
		s->FastPathOutput = TRUE;
		s->NetworkAutoDetect = 1;
		s->ConnectionType = CONNECTION_TYPE_AUTODETECT;
	}
	QLOGE("nativeInit 后 RedirectClipboard=%d", (int)context->settings->RedirectClipboard);

	(*env)->ReleaseStringUTFChars(env, host, cHost);
	(*env)->ReleaseStringUTFChars(env, user, cUser);
	(*env)->ReleaseStringUTFChars(env, domain, cDomain);
	(*env)->ReleaseStringUTFChars(env, password, cPass);
	return 0;

fail:
	if (cHost)
		(*env)->ReleaseStringUTFChars(env, host, cHost);
	if (cUser)
		(*env)->ReleaseStringUTFChars(env, user, cUser);
	if (cDomain)
		(*env)->ReleaseStringUTFChars(env, domain, cDomain);
	if (cPass)
		(*env)->ReleaseStringUTFChars(env, password, cPass);
	return -2;
}

JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeStart(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q || !q->context)
		return -1;

	if (q->threadStarted)
		return 0;

	q->stop = 0;
	if (pthread_create(&q->thread, NULL, qrdp_thread, q) != 0)
	{
		qrdp_set_error(q, "创建连接线程失败");
		q->state = ST_ERROR;
		return -2;
	}
	q->threadStarted = 1;
	return 0;
}

JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeState(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	return q ? q->state : ST_ERROR;
}

JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeFrameSeq(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	return q ? q->frameSeq : 0;
}

JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativePointerSeq(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	return q ? q->pointerSeq : 0;
}

/** 返回 [seq, valid, w, h, hotX, hotY, ARGB...]；valid=0 表示回退到内置小箭头。 */
JNIEXPORT jintArray JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativePointer(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q)
		return NULL;

	pthread_mutex_lock(&q->pointerLock);
	int seq = q->pointerSeq;
	int valid = q->pointerValid;
	int w = q->pointerWidth;
	int hgt = q->pointerHeight;
	int hx = q->pointerHotX;
	int hy = q->pointerHotY;
	int count = valid && q->pointerArgb ? w * hgt : 0;
	jintArray out = (*env)->NewIntArray(env, 6 + count);
	if (out)
	{
		jint header[6];
		header[0] = (jint)seq;
		header[1] = (jint)valid;
		header[2] = (jint)w;
		header[3] = (jint)hgt;
		header[4] = (jint)hx;
		header[5] = (jint)hy;
		(*env)->SetIntArrayRegion(env, out, 0, 6, header);
		if (count > 0)
		{
			(*env)->SetIntArrayRegion(env, out, 6, count, (const jint*)q->pointerArgb);
		}
	}
	pthread_mutex_unlock(&q->pointerLock);
	return out;
}

JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeDesktopWidth(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	return q ? q->width : 0;
}

JNIEXPORT jint JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeDesktopHeight(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	return q ? q->height : 0;
}

JNIEXPORT jstring JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeLastError(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q)
		return qrdp_new_string(env, "");
	pthread_mutex_lock(&q->lock);
	char buf[512];
	snprintf(buf, sizeof(buf), "%s", q->errmsg);
	pthread_mutex_unlock(&q->lock);
	return qrdp_new_string(env, buf);
}

JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeDestroy(JNIEnv* env, jclass cls, jlong h)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	qrdp_destroy(q);
}

/*
 * Android 应用进程默认没有 HOME / TMPDIR，而 FreeRDP 初始化时要靠它们推导
 * HOME、配置与缓存目录，取不到就直接失败（freerdp_settings_new 返回 NULL）。
 * 这里把应用私有目录写进环境变量，必须在建上下文之前调用。
 */
JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeSetWorkDir(JNIEnv* env, jclass cls, jstring dir)
{
	WINPR_UNUSED(cls);
	if (!dir)
		return;

	const char* d = (*env)->GetStringUTFChars(env, dir, NULL);
	if (!d)
		return;

	setenv("HOME", d, 1);
	setenv("TMPDIR", d, 1);
	setenv("XDG_CONFIG_HOME", d, 1);
	setenv("XDG_DATA_HOME", d, 1);

	char cache[512];
	snprintf(cache, sizeof(cache), "%s/cache", d);
	setenv("XDG_CACHE_HOME", cache, 1);

	QLOGI("工作目录: %s", d);
	(*env)->ReleaseStringUTFChars(env, dir, d);
}

/* ------------------------------------------------------------------ */
/* 输入                                                               */
/* ------------------------------------------------------------------ */

JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeMouse(JNIEnv* env, jclass cls, jlong h, jint x,
                                                        jint y, jint flags)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q || !q->instance || !q->instance->context->input || q->state != ST_CONNECTED)
	{
		QLOGE("mouse 忽略 q=%p state=%d", (void*)q, q ? q->state : -1);
		return;
	}
	BOOL ok = freerdp_input_send_mouse_event(q->instance->context->input, (UINT16)flags, (UINT16)x, (UINT16)y);
	/* 只记按钮事件，纯 MOVE 每帧都有，打日志会刷屏。 */
	if (flags & (PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3))
	{
		static int n = 0;
		if (n++ < 40)
			QLOGE("mouse flags=0x%04X x=%d y=%d ok=%d", flags, x, y, ok);
	}
}

JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeWheel(JNIEnv* env, jclass cls, jlong h, jint x,
                                                        jint y, jint delta)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q || !q->instance || !q->instance->context->input || q->state != ST_CONNECTED)
		return;

	/* 滚轮必须走普通鼠标事件；extended 仅供 X 键，发 wheel 会被
	 * Windows 判为非法鼠标 PDU（ERRINFO_INVALID_INPUT_PDU_MOUSE）并断线。
	 * 按官方 X11 客户端写法：wheel 事件不带 PTR_FLAGS_MOVE、坐标传 0，
	 * 服务端在当前鼠标位置滚动；旋转量 0x78 = 120 = 一个刻度；
	 * delta>0（手指上滑）= 滚轮朝用户转 = PTR_FLAGS_WHEEL_NEGATIVE。 */
	UINT16 flags = PTR_FLAGS_WHEEL | 0x78;
	if (delta > 0)
		flags |= PTR_FLAGS_WHEEL_NEGATIVE;
	freerdp_input_send_mouse_event(q->instance->context->input, flags, 0, 0);
}

JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeKey(JNIEnv* env, jclass cls, jlong h,
                                                      jint scancode, jboolean extended,
                                                      jboolean down)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q || !q->instance || !q->instance->context->input || q->state != ST_CONNECTED)
		return;

	UINT16 flags = 0;
	if (extended)
		flags |= KBD_FLAGS_EXTENDED;
	if (down)
		flags |= KBD_FLAGS_DOWN;
	else
		flags |= KBD_FLAGS_RELEASE;
	freerdp_input_send_keyboard_event(q->instance->context->input, flags, (UINT16)scancode);
}

JNIEXPORT void JNICALL
Java_com_qiao_remotedesk_rdp_FreeRdpSession_nativeUnicode(JNIEnv* env, jclass cls, jlong h,
                                                          jint codeUnit, jboolean down)
{
	WINPR_UNUSED(env);
	WINPR_UNUSED(cls);
	qrdp_t* q = (qrdp_t*)(intptr_t)h;
	if (!q || !q->instance || !q->instance->context->input || q->state != ST_CONNECTED)
		return;

	UINT16 flags = down ? KBD_FLAGS_DOWN : KBD_FLAGS_RELEASE;
	freerdp_input_send_unicode_keyboard_event(q->instance->context->input, flags, (UINT16)codeUnit);
}

/*
 * 注意：这里不要定义 JNI_OnLoad —— WinPR 自带一个（winpr/timezone/timezone.c），
 * 两个同时存在会让链接器报重复符号。WinPR 的版本已经返回 JNI_VERSION_1_6。
 */
