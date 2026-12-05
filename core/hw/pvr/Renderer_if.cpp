#include <atomic>
#include "Renderer_if.h"
#include "spg.h"
#include "rend/CustomTexture.h"
#include "rend/texconv.h"
#include "rend/transform_matrix.h"
#include "pvr_mem.h"
#include "cfg/option.h"
#include "emulator.h"
#include "serialize.h"
#include "hw/holly/holly_intc.h"
#include "hw/sh4/sh4_if.h"
#include "hw/sh4/sh4_core.h"
#include "hw/sh4/sh4_sched.h"
#include "profiler/fc_profiler.h"
#include "network/ggpo.h"

#include <cassert>
#include <mutex>
#include <deque>

#ifdef LIBRETRO
void retro_rend_present();
void retro_resize_renderer(int w, int h, float aspectRatio);
#endif

u32 FrameCount=1;

Renderer* renderer;

static cResetEvent renderEnd;
u32 fb_w_cur = 1;
static cResetEvent vramRollback;

// direct framebuffer write detection
static bool render_called = false;

#include <chrono>
// Vita test mode: microseconds spent per stage, read and reset by the fps log
unsigned diag_us_process = 0, diag_us_render = 0, diag_us_wait = 0, diag_frames = 0;
static inline unsigned diagNowUs() { return (unsigned)std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static bool pend_rend;
static bool rendererEnabled = true;

static bool presented;
// Vita: the emulation thread only has to wait for the part of Process() that reads emulated memory
// (TA commands and textures). The sorting/indexing that follows works on private data.
static std::atomic<bool> sceneReleasePending;
void rend_scene_parsed()
{
	if (config::EarlySceneRelease && sceneReleasePending.exchange(false))
		renderEnd.Set();
}

// Pipelined rendering: the scene of the next frame is parsed on a helper thread while the render thread
// draws the current one.
std::recursive_mutex rendGlMutex;
// breadcrumbs for the first pipelined frames (rend.PipelineRender only)
static std::atomic<int> pipeCrumbs;
#define PIPE_CRUMB(...) do { if (pipeCrumbs.load() < 400) { pipeCrumbs++; NOTICE_LOG(RENDERER, "PIPE " __VA_ARGS__); } } while (0)
static bool glHeld;								// render thread only
static cResetEvent parseKick, parseDone;
static TA_context *parseCtx;					// context given to the helper
static TA_context *pipelinedCtx;				// context whose parse belongs to the helper
static std::atomic<bool> helperActive, helperAbort, parseFailed;
static bool helperStarted;

bool rend_parse_on_helper() {
	return helperActive.load(std::memory_order_acquire);
}

static void glAcquire()
{
	if (!glHeld && config::PipelineRender) {
		rendGlMutex.lock();
		glHeld = true;
	}
}

static void glRelease()
{
	if (glHeld) {
		glHeld = false;
		rendGlMutex.unlock();
	}
}

#ifdef __vita__
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>

struct ParseAborted {};

bool rend_lock_gl_from_parser()
{
	while (!rendGlMutex.try_lock())
	{
		if (helperAbort.load(std::memory_order_acquire))
			return false;
		sceKernelDelayThread(50);
	}
	return true;
}

static void helperParse(TA_context *ctx);

static void *parseHelperMain(void *)
{
	for (;;)
	{
		parseKick.Wait();
		TA_context *ctx = parseCtx;
		if (ctx == nullptr || !helperActive)
			continue;
		PIPE_CRUMB("H parse begin %p", ctx);
		try {
			helperParse(ctx);
		} catch (...) {
			parseFailed = true;
			PIPE_CRUMB("H parse exception");
		}
		PIPE_CRUMB("H parse end");
		helperActive.store(false, std::memory_order_release);
		parseDone.Set();
	}
	return nullptr;
}

static bool startParseHelper()
{
	if (!helperStarted)
	{
		// a pthread, not a bare kernel thread: the events it waits on are pthread objects
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 0x100000);
		pthread_t th;
		if (pthread_create(&th, &attr, parseHelperMain, nullptr) == 0)
			helperStarted = true;
		pthread_attr_destroy(&attr);
	}
	return helperStarted;
}

// Wait for the helper to be idle. Called before anything that invalidates the context it works on.
static void joinParseHelper()
{
	if (!helperStarted)
		return;
	PIPE_CRUMB("join helper (active %d)", (int)helperActive.load());
	helperAbort = true;
	while (helperActive.load(std::memory_order_acquire))
		sceKernelDelayThread(100);
	helperAbort = false;
	pipelinedCtx = nullptr;
	parseDone.Reset();
}
#else
bool rend_lock_gl_from_parser() { return true; }
static void joinParseHelper() {}
#endif
static u32 fbAddrHistory[2] { 1, 1 };

class PvrMessageQueue
{
	using lock_guard = std::lock_guard<std::mutex>;

public:
	enum MessageType { NoMessage = -1, Render, RenderFramebuffer, Present, Stop };
	struct Message
	{
		Message() = default;
		Message(MessageType type, FramebufferInfo config)
			: type(type), config(config) {}

		MessageType type = NoMessage;
		FramebufferInfo config;
	};

	void enqueue(MessageType type, FramebufferInfo config = FramebufferInfo())
	{
		Message msg { type, config };
		if (config::ThreadedRendering)
		{
			// FIXME need some synchronization to avoid blinking in densha de go
			// or use !threaded rendering for emufb?
			// or read framebuffer vram on emu thread
			bool dupe;
			do {
				dupe = false;
				{
					const lock_guard lock(mutex);
					for (const auto& m : queue)
						if (m.type == type) {
							dupe = true;
							break;
						}
					if (!dupe || type == Present) {
						// Bound the queue to keep the emu-thread producer and
						// the renderer-thread consumer from drifting apart.
						// Render/RenderFramebuffer/Stop are already deduplicated
						// above, but Present is intentionally allowed to repeat
						// and can stack up indefinitely if the consumer stalls
						// (notably under libretro frontends, which drive the
						// swap from their own video callback). Unbounded growth
						// here is the producer side of progressive audio/video
						// drift in long sessions: the SH4 keeps running ahead
						// while pending Presents pile up. Drop the oldest
						// pending Present to keep latency bounded.
						constexpr size_t MAX_QUEUE_DEPTH = 4;
						if (queue.size() >= MAX_QUEUE_DEPTH)
						{
							for (auto it = queue.begin(); it != queue.end(); ++it)
							{
								if (it->type == Present)
								{
									queue.erase(it);
									break;
								}
							}
						}
						queue.push_back(msg);
						dupe = false;
					}
				}
				if (dupe)
				{
					if (type == Stop)
						return;
					dequeueEvent.Wait();
				}
			} while (dupe);
			enqueueEvent.Set();
		}
		else
		{
			setDefaultRoundingMode();
			// drain the queue after switching to !threaded rendering
			while (!queue.empty())
				waitAndExecute();
			execute(msg);
			Sh4cntx.restoreHostRoundingMode();
		}
	}

	bool waitAndExecute(int timeoutMs = -1)
	{
		glAcquire();
		return execute(dequeue(timeoutMs));
	}

	void reset() {
		const lock_guard lock(mutex);
		queue.clear();
	}

	void cancelEnqueue()
	{
		const lock_guard lock(mutex);
		for (auto it = queue.begin(); it != queue.end(); )
		{
			if (it->type != Render)
				it = queue.erase(it);
			else
				++it;
		}
		dequeueEvent.Set();
	}
private:
	Message dequeue(int timeoutMs = -1)
	{
		FC_PROFILE_SCOPE;

		Message msg;
		while (true)
		{
			{
				const lock_guard lock(mutex);
				if (!queue.empty())
				{
					msg = queue.front();
					queue.pop_front();
				}
			}
			if (msg.type != NoMessage) {
				dequeueEvent.Set();
				break;
			}
			glRelease();
			if (timeoutMs == -1)
				enqueueEvent.Wait();
			else if (!enqueueEvent.Wait(timeoutMs))
			{
				glAcquire();
				break;
			}
			glAcquire();
		}
		return msg;
	}

	bool execute(Message msg)
	{
		switch (msg.type)
		{
		case Render:
			render();
			return true;
		case RenderFramebuffer:
			renderFramebuffer(msg.config);
			return true;
		case Present:
			present();
			return true;
		case Stop:
		case NoMessage:
		default:
			return false;
		}
	}

	void render()
	{
		FC_PROFILE_SCOPE;

		TA_context *taContext = DequeueRender();
		if (taContext == nullptr)
			return;
		renderer->processGpuCleanupOperations();

		// tile clipping is used to calculate framebuffer size in RTT below
		setTileClipping(taContext->rend);
		int width, height;
		getScaledFramebufferSize(taContext->rend, width, height);
		taContext->rend.framebufferWidth = width;
		taContext->rend.framebufferHeight = height;
		bool renderToScreen = !taContext->rend.isRTT && !config::EmulateFramebuffer;
#ifdef __vita__
		if (taContext == pipelinedCtx)
		{
			renderPipelined(taContext);
			return;
		}
#endif
#ifdef LIBRETRO
		if (renderToScreen)
			retro_resize_renderer(taContext->rend.framebufferWidth, taContext->rend.framebufferHeight,
					getOutputFramebufferAspectRatio());
#endif
		{
			FC_PROFILE_SCOPE_NAMED("Renderer::Process");
			try {
				unsigned t0 = diagNowUs();
				sceneReleasePending = renderToScreen;
				renderer->Process(taContext);
				diag_us_process += diagNowUs() - t0; diag_frames++;
			} catch (...) {
				sceneReleasePending = false;
				renderEnd.Set();
				rend_allow_rollback();
				FinishRender(taContext);
				throw;
			}
		}

		if (renderToScreen && sceneReleasePending.exchange(false))
			// If rendering to texture or in full framebuffer emulation, continue locking until the frame is rendered
			renderEnd.Set();
		rend_allow_rollback();
		{
			FC_PROFILE_SCOPE_NAMED("Renderer::Render");
			try {
				unsigned t0 = diagNowUs();
				renderer->Render();
				diag_us_render += diagNowUs() - t0;
			} catch (...) {
				if (!renderToScreen)
					renderEnd.Set();
				FinishRender(taContext);
				throw;
			}
		}

		if (!renderToScreen)
			renderEnd.Set();
		else if (config::DelayFrameSwapping && fb_w_cur == FB_R_SOF1)
			present();

		//clear up & free data ..
		FinishRender(taContext);
	}

#ifdef __vita__
	// The helper thread has parsed (or is still parsing) this context
	void renderPipelined(TA_context *taContext)
	{
		const bool renderToScreen = !taContext->rend.isRTT && !config::EmulateFramebuffer;
		// let the helper take the graphics lock if it needs it to finish
		PIPE_CRUMB("R wait parse %p", taContext);
		glRelease();
		parseDone.Wait();
		glAcquire();
		PIPE_CRUMB("R got parse, failed %d", (int)parseFailed.load());
		pipelinedCtx = nullptr;
		rend_allow_rollback();
		if (parseFailed.exchange(false))
		{
			WARN_LOG(PVR, "Scene parsing failed: frame dropped");
			if (!renderToScreen)
				renderEnd.Set();
			FinishRender(taContext);
			return;
		}
		// From here the emulation may queue the next frame and the helper may parse it while we draw
		const bool slotReleased = renderToScreen;
		if (slotReleased)
			ReleaseRenderSlot(taContext);
		try {
			PIPE_CRUMB("R finish");
			renderer->ProcessFinish(taContext);
			unsigned t0 = diagNowUs();
			PIPE_CRUMB("R render");
			renderer->Render();
			diag_us_render += diagNowUs() - t0;
			PIPE_CRUMB("R rendered");
		} catch (...) {
			if (!renderToScreen)
				renderEnd.Set();
			if (slotReleased)
				RecycleRenderContext(taContext);
			else
				FinishRender(taContext);
			throw;
		}
		if (!renderToScreen)
			renderEnd.Set();
		else if (config::DelayFrameSwapping && fb_w_cur == FB_R_SOF1)
			present();
		PIPE_CRUMB("R presented");
		if (slotReleased)
			RecycleRenderContext(taContext);
		else
			FinishRender(taContext);
	}
#endif

	void renderFramebuffer(const FramebufferInfo& config)
	{
		FC_PROFILE_SCOPE;
		renderer->processGpuCleanupOperations();

#ifdef LIBRETRO
		int w, h;
		getDCFramebufferReadSize(config, w, h);
		retro_resize_renderer(w, h, getDCFramebufferAspectRatio());
#endif
		renderer->RenderFramebuffer(config);
	}

	void present()
	{
		FC_PROFILE_SCOPE;

		if (renderer->Present())
		{
			presented = true;
			if (!config::ThreadedRendering && !ggpo::active())
				emu.getSh4Executor()->Stop();
#ifdef LIBRETRO
			retro_rend_present();
#endif
		}
	}

	std::mutex mutex;
	cResetEvent enqueueEvent;
	cResetEvent dequeueEvent;
	std::deque<Message> queue;
};

static PvrMessageQueue pvrQueue;

#ifdef __vita__
static void helperParse(TA_context *ctx)
{
	// same preparation as PvrMessageQueue::render()
	setTileClipping(ctx->rend);
	int width, height;
	getScaledFramebufferSize(ctx->rend, width, height);
	ctx->rend.framebufferWidth = width;
	ctx->rend.framebufferHeight = height;
	const bool renderToScreen = !ctx->rend.isRTT && !config::EmulateFramebuffer;
	unsigned t0 = diagNowUs();
	try {
		renderer->ProcessParse(ctx);
	} catch (...) {
		diag_us_process += diagNowUs() - t0; diag_frames++;
		if (renderToScreen && sceneReleasePending.exchange(false))
			renderEnd.Set();
		throw;
	}
	diag_us_process += diagNowUs() - t0; diag_frames++;
	if (renderToScreen && sceneReleasePending.exchange(false))
		renderEnd.Set();
}
#endif

bool rend_single_frame(const bool& enabled)
{
	FC_PROFILE_SCOPE;

	const int timeout = SPG_CONTROL.isPAL() ? 23 : 20;
	presented = false;
	while (enabled && !presented)
		if (!pvrQueue.waitAndExecute(timeout))
			return false;
	return true;
}

class SwapIntervalDetector
{
public:
	SwapIntervalDetector() {
		EventManager::listen(Event::LoadState, eventHandler, this);
		reset();
	}
	~SwapIntervalDetector() {
		EventManager::unlisten(Event::LoadState, eventHandler, this);
	}

	void render()
	{
		u64 now = sh4_sched_now64();
		if (lastRender != 0)
			renderInterval = now - lastRender;
		lastRender = now;
		renders++;
	}

	void vblank()
	{
		avgRenderInterval = 0.1f * renderInterval + 0.9f * avgRenderInterval;

		// Force transition to 60 FPS if the game swap interval is 1 for 3 consecutive frames.
		// Displaying a 60 FPS game at 30 FPS makes the game run in slo-mo and breaks audio.
		if (renders != 0)
		{
			renders = 0;
			rendersFullSpeed++;
			if (rendersFullSpeed >= 3)
			{
				// force 60/50 FPS now
				lastInterval = 1;
				currentInterval = 1;
				return;
			}
		}
		else {
			rendersFullSpeed = 0;
		}

		const float vblankPerRender = avgRenderInterval / (SPG_CONTROL.isPAL() ? 20_sh4ms : 16667_sh4us);
		int interval = std::round(vblankPerRender);
		float frac = std::abs(vblankPerRender - interval);

		if ((interval == 2 && frac <= .05f)
				|| (interval == 1 && frac <= .2f))
		{
			if (lastInterval == (int)interval)
			{
				if (++stable >= 10)
					currentInterval = std::min(lastInterval, 2);
				unstable = 0;
			}
			else
			{
				stable = 0;
				lastInterval = interval;
				unstable++;
			}
		}
		else {
			stable = 0;
			unstable++;
		}
		if (unstable >= 30 && vblankPerRender < 2.f)
			// Force swap interval to 1 if the frame rate is off over 30 frames
			// Helps with games that render slightly above 30 FPS (ECCO 33 FPS, Armada ~40 FPS)
			currentInterval = 1;
	}

	int swapInterval() const {
		return currentInterval;
	}

	void reset()
	{
		lastInterval = 1;
		stable = 0;
		unstable = 0;
		currentInterval = 1;

		lastRender = 0;
		renderInterval = 0;
		avgRenderInterval = 0.f;
		renders = 0;
		rendersFullSpeed = 0;
	}

private:
	static void eventHandler(Event event, void *arg) {
		SwapIntervalDetector *self = (SwapIntervalDetector *)arg;
		self->lastRender = 0;
		self->lastInterval = 1;
	}

	int lastInterval;
	int stable;
	int unstable;
	int currentInterval;

	u64 lastRender;
	u64 renderInterval;
	float avgRenderInterval;
	int renders;
	int rendersFullSpeed;
};
static SwapIntervalDetector swapIntervalDetector;


Renderer* rend_GLES2();
Renderer* rend_GL4();
Renderer* rend_norend();
Renderer* rend_Vulkan();
Renderer* rend_OITVulkan();
Renderer* rend_DirectX9();
Renderer* rend_DirectX11();
Renderer* rend_OITDirectX11();

static void rend_create_renderer()
{
#ifdef NO_REND
	renderer	 = rend_norend();
#else
	switch (config::RendererType)
	{
	default:
#ifdef USE_OPENGL
	case RenderType::OpenGL:
		renderer = rend_GLES2();
		break;
#if !defined(GLES2) && !defined(__APPLE__) && !defined(__vita__)
	case RenderType::OpenGL_OIT:
		renderer = rend_GL4();
		break;
#endif
#endif
#ifdef USE_VULKAN
	case RenderType::Vulkan:
		renderer = rend_Vulkan();
		break;
	case RenderType::Vulkan_OIT:
		renderer = rend_OITVulkan();
		break;
#endif
#ifdef USE_DX9
	case RenderType::DirectX9:
		renderer = rend_DirectX9();
		break;
#endif
#ifdef USE_DX11
	case RenderType::DirectX11:
		renderer = rend_DirectX11();
		break;
	case RenderType::DirectX11_OIT:
		renderer = rend_OITDirectX11();
		break;
#endif
	}
#endif
}

bool rend_init_renderer()
{
	rendererEnabled = true;
	if (renderer == nullptr)
		rend_create_renderer();
	bool success = renderer != nullptr && renderer->Init();
	if (!success) {
		delete renderer;
		renderer = rend_norend();
		renderer->Init();
	}
	return success;
}

void rend_term_renderer()
{
	// Drain and stop the queue first so that any in-flight Render/Present
	// messages cannot be dispatched against a renderer that is about to be
	// destroyed. This is called from many libretro entry points (context
	// reset/destroy, deinit, content load, renderer switch) where the emu
	// thread may still be holding queued work; without cancelling first
	// we can race the consumer thread into a null renderer dereference and
	// also leave the producer side wedged, which manifests as audio/video
	// drift after a renderer switch.
	rend_cancel_emu_wait();
	joinParseHelper();

	if (renderer != nullptr)
	{
		custom_texture.invalidateGpuPreloads();
		renderer->Term();
		delete renderer;
		renderer = nullptr;
	}
}

void rend_process_custom_texture_preloads()
{
	if (renderer != nullptr)
	{
		renderer->processGpuCleanupOperations();
		renderer->processCustomTexturePreloads();
	}
}

bool rend_supports_gpu_texture_preload()
{
	return renderer != nullptr && renderer->supportsGpuTexturePreload();
}

std::shared_ptr<GpuPreloadedTexture> Renderer::findGpuPreloadedTexture(
		u32 currentHash, u32 oldVqHash, u32 oldHash) const
{
	const auto find = [this](u32 hash) -> std::shared_ptr<GpuPreloadedTexture> {
		const auto found = gpuPreloadedTextures.find(hash);
		return found == gpuPreloadedTextures.end() ? nullptr : found->second;
	};
	if (auto texture = find(currentHash))
		return texture;
	if (oldVqHash != 0)
		if (auto texture = find(oldVqHash))
			return texture;
	if (oldHash != 0)
		return find(oldHash);
	return nullptr;
}

void Renderer::addGpuPreloadedTexture(u32 hash, std::shared_ptr<GpuPreloadedTexture> texture)
{
	assert(texture);
	gpuPreloadedTextures.emplace(hash, std::move(texture));
}

void Renderer::clearGpuPreloadedTextures()
{
	gpuPreloadedTextures.clear();
}

void Renderer::processGpuCleanupOperations()
{
	if (custom_texture.consumeGpuCleanupOperations())
	{
		clearTextureCache();
		clearGpuPreloadedTextures();
		resetTextureCache = false;
	}
}

void rend_reset()
{
	joinParseHelper();
	FinishRender(DequeueRender());
	render_called = false;
	pend_rend = false;
	FrameCount = 1;
	fb_w_cur = 1;
	pvrQueue.reset();
	rendererEnabled = true;
	fbAddrHistory[0] = 1;
	fbAddrHistory[1] = 1;
	swapIntervalDetector.reset();
}

unsigned diag_game_frames, diag_game_rtt;
void rend_start_render()
{
	render_called = true;
	diag_game_frames++;
	pend_rend = false;

	TA_context *ctx = nullptr;
	u32 addresses[MAX_PASSES];
	int count = getTAContextAddresses(addresses);
	if (count > 0)
	{
		ctx = tactx_Pop(addresses[0]);
		if (ctx != nullptr)
		{
			TA_context *linkedCtx = ctx;
			for (int i = 1; i < count; i++)
			{
				linkedCtx->nextContext = tactx_Pop(addresses[i]);
				if (linkedCtx->nextContext != nullptr)
					linkedCtx = linkedCtx->nextContext;
				else
					INFO_LOG(PVR, "rend_start_render: Context%d @ %x not found", i, addresses[i]);
			}
		}
		else
			INFO_LOG(PVR, "rend_start_render: Context0 @ %x not found", addresses[0]);
	}
	else
		INFO_LOG(PVR, "rend_start_render: No context not found");

	scheduleRenderDone(ctx);

	if (ctx == nullptr)
		return;

	FillBGP(ctx);

	ctx->rend.isRTT = (FB_W_SOF1 & 0x1000000) != 0;
	if (ctx->rend.isRTT) diag_game_rtt++;
	ctx->rend.fb_W_SOF1 = FB_W_SOF1;
	ctx->rend.fb_W_CTRL.full = FB_W_CTRL.full;

	ctx->rend.globClip.x = (TA_GLOB_TILE_CLIP.tile_x_num + 1) * 32;
	ctx->rend.globClip.y = (TA_GLOB_TILE_CLIP.tile_y_num + 1) * 32;
	ctx->rend.scaler_ctl = SCALER_CTL;
	ctx->rend.fbClip.origin.x = FB_X_CLIP.min;
	ctx->rend.fbClip.origin.y = FB_Y_CLIP.min;
	ctx->rend.fbClip.size.x = FB_X_CLIP.max - FB_X_CLIP.min + 1;
	ctx->rend.fbClip.size.y = FB_Y_CLIP.max - FB_Y_CLIP.min + 1;
	ctx->rend.fb_W_LINESTRIDE = FB_W_LINESTRIDE.stride;

	ctx->rend.fog_clamp_min = FOG_CLAMP_MIN;
	ctx->rend.fog_clamp_max = FOG_CLAMP_MAX;

	if (!ctx->rend.isRTT)
	{
		if (FB_W_SOF1 != fbAddrHistory[0] && FB_W_SOF1 != fbAddrHistory[1])
		{
			ctx->rend.clearFramebuffer = true;
			fbAddrHistory[0] = fbAddrHistory[1];
			fbAddrHistory[1] = FB_W_SOF1;
		}
		else {
			ctx->rend.clearFramebuffer = false;
		}
		ggpo::endOfFrame();
		swapIntervalDetector.render();
		if (!config::EmulateFramebuffer)
			ctx->rend.swapInterval = swapIntervalDetector.swapInterval();
		else
			ctx->rend.swapInterval = 1;
	}

	if (QueueRender(ctx))
	{
		palette_update();
		pend_rend = true;
#ifdef __vita__
		if (config::PipelineRender && config::ThreadedRendering && renderer != nullptr && renderer->canSplitProcess()
				&& startParseHelper())
		{
			parseFailed = false;
			parseDone.Reset();
			sceneReleasePending = !ctx->rend.isRTT && !config::EmulateFramebuffer;
			PIPE_CRUMB("E kick %p rtt %d", ctx, (int)ctx->rend.isRTT);
			parseCtx = ctx;
			pipelinedCtx = ctx;
			helperActive.store(true, std::memory_order_release);
			parseKick.Set();
		}
#endif
		pvrQueue.enqueue(PvrMessageQueue::Render);
		if (!config::DelayFrameSwapping && !ctx->rend.isRTT && !config::EmulateFramebuffer)
			pvrQueue.enqueue(PvrMessageQueue::Present);
	}
}

int rend_end_render(int tag, int cycles, int jitter, void *arg)
{
	if (settings.platform.isNaomi2())
	{
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE);
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE_isp);
		asic_RaiseInterruptBothCLX(holly_RENDER_DONE_vd);
	}
	else
	{
		asic_RaiseInterrupt(holly_RENDER_DONE);
		asic_RaiseInterrupt(holly_RENDER_DONE_isp);
		asic_RaiseInterrupt(holly_RENDER_DONE_vd);
	}
	if (pend_rend && config::ThreadedRendering && !config::NoRenderWait) {
		unsigned t0 = diagNowUs();
		renderEnd.Wait();
		diag_us_wait += diagNowUs() - t0;
	}

	return 0;
}

void rend_vblank()
{
	if (config::EmulateFramebuffer
			|| (!render_called && FB_R_CTRL.fb_enable && FramebufferWatcher::Instance().isDirty()))
	{
		if (rend_is_enabled())
		{
			FramebufferInfo fbInfo;
			fbInfo.update();
			pvrQueue.enqueue(PvrMessageQueue::RenderFramebuffer, fbInfo);
			pvrQueue.enqueue(PvrMessageQueue::Present);
			if (!config::EmulateFramebuffer)
				DEBUG_LOG(PVR, "Direct framebuffer write detected");
		}
	}

	render_called = false;
	emu.vblank();
	swapIntervalDetector.vblank();
}

void rend_cancel_emu_wait()
{
	if (config::ThreadedRendering)
	{
		FinishRender(NULL);
		renderEnd.Set();
		rend_allow_rollback();
		pvrQueue.cancelEnqueue();
		// Needed for android where this function may be called
		// from a thread different from the UI one
		pvrQueue.enqueue(PvrMessageQueue::Stop);
	}
}

void rend_set_fb_write_addr(u32 fb_w_sof1)
{
	if (fb_w_sof1 & 0x1000000)
		// render to texture
		return;
	fb_w_cur = fb_w_sof1;
}

void rend_swap_frame(u32 fb_r_sof)
{
	if (!config::EmulateFramebuffer && fb_r_sof == fb_w_cur && rend_is_enabled())
		pvrQueue.enqueue(PvrMessageQueue::Present);
}

void rend_disable_rollback()
{
	vramRollback.Reset();
}

void rend_allow_rollback()
{
	vramRollback.Set();
}

void rend_start_rollback()
{
	if (config::ThreadedRendering)
		vramRollback.Wait();
}

void rend_enable_renderer(bool enabled) {
	rendererEnabled = enabled;
}

bool rend_is_enabled() {
	return rendererEnabled;
}

void rend_serialize(Serializer& ser)
{
	ser << fb_w_cur;
	ser << render_called;
	FramebufferWatcher::Instance().serialize(ser);
}
void rend_deserialize(Deserializer& deser)
{
	deser >> fb_w_cur;
	deser >> render_called;
	FramebufferWatcher::Instance().deserialize(deser);
	pend_rend = false;
	fbAddrHistory[0] = 1;
	fbAddrHistory[1] = 1;
}
