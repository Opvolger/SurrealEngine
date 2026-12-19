
#include "Precomp.h"
#include "GLRenderDevice.h"
#include <chrono>

// The scene colour buffers. The scene shader clamps its output to 0-1, so RGBA8 loses nothing visible;
// RGBA16F doubles the bandwidth and tile memory, which tile-based GPUs (PowerVR, Mali) pay for dearly.
// HDR keeps the float format, as does SE_GL_SCENE_RGBA16F=1.
static GLenum SceneColorFormat(bool hdr)
{
	static const bool useFloat = std::getenv("SE_GL_SCENE_RGBA16F") != nullptr;
	return (hdr || useFloat) ? GL_RGBA16F : GL_RGBA8;
}

// SE_LOG_FPS: per-frame counters of what can split a render pass in the driver.
static struct { int frames = 0, flushes = 0, emptyFlushes = 0, draws = 0, ubo = 0, uploads = 0, rectUploads = 0; double swapMs = 0.0; } glFrameCounters;

#include "GLCachedTexture.h"
#include "GLTextureUploader.h"
#include "GLFileResource.h"
#include "GLShutdownStep.h"
#include "Utils/UTF16.h"
#include "Utils/Logger.h"
#include "Math/halffloat.h"
#include "Packages/Engine/Resources/Level/UModel.h"
#include <surrealwidgets/core/widget.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

static Widget* InitGLWidget = nullptr;
extern "C"
{
	void* IntGetProcAddress(const GLubyte* name)
	{
		return reinterpret_cast<void*>(InitGLWidget->GetGLProcAddress((const char*)name));
	}
}

static void APIENTRY GLDebugCallback(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar* message, const void* userParam)
{
	// Notifications are mostly informational spam (buffer usage hints etc.) - skip those
	if (severity == GL_DEBUG_SEVERITY_NOTIFICATION)
		return;

	fprintf(stderr, "[GL] %s\n", message);
}

GLRenderDevice::GLRenderDevice(Widget* InViewport)
{
	Viewport = InViewport;
	if (!Init(Viewport->GetNativePixelWidth(), Viewport->GetNativePixelHeight(), false))
		Exception::Throw("Could not init GLRenderDevice");
}

GLRenderDevice::~GLRenderDevice()
{
	Exit();
}

int GLRenderDevice::GetSettingsMultisample()
{
	switch (AntialiasMode)
	{
	default:
	case 0: return 0;
	case 1: return 2;
	case 2: return 4;
	}
}

bool GLRenderDevice::Init(int NewX, int NewY, bool Fullscreen)
{
	ActiveHdr = Hdr;
	BufferCount = UseVSync ? 2 : 3;

	try
	{
		Viewport->CreateGLContext();
		Viewport->MakeGLContextCurrent();

		InitGLWidget = Viewport;
		int result = ogl_LoadFunctions();
		InitGLWidget = nullptr;
		if (result == ogl_LOAD_FAILED)
			throw std::runtime_error("ogl_LoadFunctions failed");

		fprintf(stderr, "[GL] Vendor: %s\n", glGetString(GL_VENDOR));
		fprintf(stderr, "[GL] Renderer: %s\n", glGetString(GL_RENDERER));
		fprintf(stderr, "[GL] Version: %s\n", glGetString(GL_VERSION));
		fprintf(stderr, "[GL] Shading language version: %s\n", glGetString(GL_SHADING_LANGUAGE_VERSION));

		if (UseDebugLayer && glDebugMessageCallback)
		{
			glEnable(GL_DEBUG_OUTPUT);
			glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
			glDebugMessageCallback(GLDebugCallback, nullptr);
		}

		CreateScenePass();
		CreatePresentPass();
		CreateBloomPass();

		Textures.reset(new GLTextureManager(this));
		Uploads.reset(new GLUploadManager(this));
	}
	catch (const std::exception& e)
	{
		LogMessage(std::string("Could not create opengl renderer: ") + e.what());
		Exit();
		return false;
	}

	if (!SetRes(NewX, NewY, Fullscreen))
	{
		Exit();
		return false;
	}

	return true;
}

bool GLRenderDevice::SetRes(int NewX, int NewY, bool Fullscreen)
{
	CurrentSizeX = NewX;
	CurrentSizeY = NewY;
	CurrentFullscreen = Fullscreen;

	BufferCount = UseVSync ? 2 : 3;

	Flush(1);
	return true;
}

void GLRenderDevice::Exit()
{
	LogMessage("GLDrv: exit called");

	// The destructor runs this while a failed frame's exception may still be unwinding, and a
	// second exception from here would end the process before the first one is reported. Each
	// step is therefore guarded on its own, so one failing step does not skip the ones after it.
	auto log = [](const std::string& message) { LogMessage("GLDrv: shutdown step failed: " + message); };
	GLShutdownStep("UnmapVertices", [&] { UnmapVertices(); }, log);
	GLShutdownStep("Uploads.reset", [&] { Uploads.reset(); }, log);
	GLShutdownStep("Textures.reset", [&] { Textures.reset(); }, log);
	GLShutdownStep("ReleasePresentPass", [&] { ReleasePresentPass(); }, log);
	GLShutdownStep("ReleaseBloomPass", [&] { ReleaseBloomPass(); }, log);
	GLShutdownStep("ReleaseScenePass", [&] { ReleaseScenePass(); }, log);
	GLShutdownStep("ReleaseSceneBuffers", [&] { ReleaseSceneBuffers(); }, log);
}

void GLRenderDevice::ResizeSceneBuffers(int width, int height, int multisample)
{
	multisample = std::max(multisample, 1);

	if (SceneBuffers.Width == width && SceneBuffers.Height == height && multisample == SceneBuffers.Multisample && SceneBuffers.ColorBuffer && SceneBuffers.HitBuffer && SceneBuffers.PPHitBuffer && SceneBuffers.StagingHitBuffer && SceneBuffers.DepthBuffer && SceneBuffers.PPImage[0] && SceneBuffers.PPImage[1])
		return;

	SceneBuffers.Framebuffer.reset();
	SceneBuffers.HitFramebuffer.reset();
	SceneBuffers.PPHitFramebuffer.reset();
	for (int i = 0; i < 2; i++)
	{
		SceneBuffers.PPFramebuffer[i].reset();
		SceneBuffers.PPImage[i].reset();
	}
	SceneBuffers.ColorBuffer.reset();
	SceneBuffers.StagingHitBuffer.reset();
	SceneBuffers.PPHitBuffer.reset();
	SceneBuffers.HitBuffer.reset();
	SceneBuffers.DepthBuffer.reset();

	for (PPBlurLevel& level : SceneBuffers.BlurLevels)
	{
		level.VTexture.reset();
		level.VFramebuffer.reset();
		level.HTexture.reset();
		level.HFramebuffer.reset();
	}

	SceneBuffers.Width = width;
	SceneBuffers.Height = height;
	SceneBuffers.Multisample = multisample;

	SceneBuffers.ColorBuffer = std::make_shared<GLTexture2D>();
	if (SceneBuffers.Multisample > 1)
	{
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, SceneBuffers.ColorBuffer->Handle);
		SetDebugName(SceneBuffers.ColorBuffer, "SceneBuffers.ColorBuffer");
		glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, SceneBuffers.Multisample, SceneColorFormat(ActiveHdr), SceneBuffers.Width, SceneBuffers.Height, GL_FALSE);
		glTexParameteri(GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexStorage2DMultisample(SceneBuffers.ColorBuffer) failed");
	}
	else
	{
		glBindTexture(GL_TEXTURE_2D, SceneBuffers.ColorBuffer->Handle);
		SetDebugName(SceneBuffers.ColorBuffer, "SceneBuffers.ColorBuffer");
		glTexImage2D(GL_TEXTURE_2D, 0, SceneColorFormat(ActiveHdr), SceneBuffers.Width, SceneBuffers.Height, 0, GL_RGBA, GL_FLOAT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexImage2D(SceneBuffers.ColorBuffer) failed");
	}

	SceneBuffers.HitBuffer = std::make_shared<GLTexture2D>();
	if (SceneBuffers.Multisample > 1)
	{
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, SceneBuffers.HitBuffer->Handle);
		SetDebugName(SceneBuffers.HitBuffer, "SceneBuffers.HitBuffer");
		glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, SceneBuffers.Multisample, GL_R32UI, SceneBuffers.Width, SceneBuffers.Height, GL_FALSE);
		glTexParameteri(GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexStorage2DMultisample(SceneBuffers.HitBuffer) failed");
	}
	else
	{
		glBindTexture(GL_TEXTURE_2D, SceneBuffers.HitBuffer->Handle);
		SetDebugName(SceneBuffers.HitBuffer, "SceneBuffers.HitBuffer");
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, SceneBuffers.Width, SceneBuffers.Height, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexImage2D(SceneBuffers.HitBuffer) failed");
	}

	SceneBuffers.PPHitBuffer = std::make_shared<GLTexture2D>();
	glBindTexture(GL_TEXTURE_2D, SceneBuffers.PPHitBuffer->Handle);
	SetDebugName(SceneBuffers.PPHitBuffer, "SceneBuffers.PPHitBuffer");
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, SceneBuffers.Width, SceneBuffers.Height, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	ThrowIfGLError("glTexImage2D(SceneBuffers.PPHitBuffer) failed");

	// To do: staging buffers can't be textures in OpenGL
	SceneBuffers.StagingHitBuffer = std::make_shared<GLTexture2D>();
	glBindTexture(GL_TEXTURE_2D, SceneBuffers.StagingHitBuffer->Handle);
	SetDebugName(SceneBuffers.StagingHitBuffer, "SceneBuffers.StagingHitBuffer");
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, SceneBuffers.Width, SceneBuffers.Height, 0, GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	ThrowIfGLError("glTexImage2D(SceneBuffers.StagingHitBuffer) failed");

	SceneBuffers.DepthBuffer = std::make_shared<GLTexture2D>();
	if (SceneBuffers.Multisample > 1)
	{
		glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, SceneBuffers.DepthBuffer->Handle);
		SetDebugName(SceneBuffers.DepthBuffer, "SceneBuffers.DepthBuffer");
		glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, SceneBuffers.Multisample, GL_DEPTH32F_STENCIL8, SceneBuffers.Width, SceneBuffers.Height, GL_FALSE);
		glTexParameteri(GL_TEXTURE_2D_MULTISAMPLE, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexStorage2DMultisample(SceneBuffers.DepthBuffer) failed");
	}
	else
	{
		glBindTexture(GL_TEXTURE_2D, SceneBuffers.DepthBuffer->Handle);
		SetDebugName(SceneBuffers.DepthBuffer, "SceneBuffers.DepthBuffer");
		glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH32F_STENCIL8, SceneBuffers.Width, SceneBuffers.Height, 0, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexImage2D(SceneBuffers.DepthBuffer) failed");
	}

	for (int i = 0; i < 2; i++)
	{
		SceneBuffers.PPImage[i] = std::make_shared<GLTexture2D>();
		glBindTexture(GL_TEXTURE_2D, SceneBuffers.PPImage[i]->Handle);
		SetDebugName(SceneBuffers.PPImage[i], "SceneBuffers.PPImage");
		glTexImage2D(GL_TEXTURE_2D, 0, SceneColorFormat(ActiveHdr), SceneBuffers.Width, SceneBuffers.Height, 0, GL_RGBA, GL_FLOAT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexImage2D(SceneBuffers.PPImage) failed");
	}

	SceneBuffers.Framebuffer = std::make_shared<GLFramebuffer>();
	glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.Framebuffer->Handle);
	SetDebugName(SceneBuffers.Framebuffer, "SceneBuffers.Framebuffer");
	glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, SceneBuffers.ColorBuffer->Handle, 0);
	if (!std::getenv("SE_GL_NO_HITBUFFER"))
		glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, SceneBuffers.HitBuffer->Handle, 0);
	glFramebufferTexture(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, SceneBuffers.DepthBuffer->Handle, 0);
	ThrowIfGLError("Creating SceneBuffers.Framebuffer failed");

	SceneBuffers.HitFramebuffer = std::make_shared<GLFramebuffer>();
	glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.HitFramebuffer->Handle);
	SetDebugName(SceneBuffers.HitFramebuffer, "SceneBuffers.HitFramebuffer");
	glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, SceneBuffers.HitBuffer->Handle, 0);
	ThrowIfGLError("Creating SceneBuffers.HitFramebuffer failed");

	SceneBuffers.PPHitFramebuffer = std::make_shared<GLFramebuffer>();
	glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.PPHitFramebuffer->Handle);
	SetDebugName(SceneBuffers.PPHitFramebuffer, "SceneBuffers.PPHitFramebuffer");
	glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, SceneBuffers.PPHitBuffer->Handle, 0);
	ThrowIfGLError("Creating SceneBuffers.PPHitFramebuffer failed");

	for (int i = 0; i < 2; i++)
	{
		SceneBuffers.PPFramebuffer[i] = std::make_shared<GLFramebuffer>();
		glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.PPFramebuffer[i]->Handle);
		SetDebugName(SceneBuffers.PPFramebuffer[i], "SceneBuffers.PPFramebuffer");
		glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, SceneBuffers.PPImage[i]->Handle, 0);
		ThrowIfGLError("Creating SceneBuffers.PPFramebuffer failed");
	}

	int bloomWidth = width;
	int bloomHeight = height;
	for (PPBlurLevel& level : SceneBuffers.BlurLevels)
	{
		bloomWidth = (bloomWidth + 1) / 2;
		bloomHeight = (bloomHeight + 1) / 2;

		level.VTexture = std::make_shared<GLTexture2D>();
		glBindTexture(GL_TEXTURE_2D, level.VTexture->Handle);
		SetDebugName(level.VTexture, "SceneBuffers.BlurLevels.VTexture");
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, bloomWidth, bloomHeight, 0, GL_RGBA, GL_FLOAT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexImage2D(SceneBuffers.BlurLevels.VTexture) failed");

		level.HTexture = std::make_shared<GLTexture2D>();
		glBindTexture(GL_TEXTURE_2D, level.HTexture->Handle);
		SetDebugName(level.HTexture, "SceneBuffers.BlurLevels.HTexture");
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, bloomWidth, bloomHeight, 0, GL_RGBA, GL_FLOAT, nullptr);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
		ThrowIfGLError("glTexImage2D(SceneBuffers.BlurLevels.HTexture) failed");

		level.VFramebuffer = std::make_shared<GLFramebuffer>();
		glBindFramebuffer(GL_FRAMEBUFFER, level.VFramebuffer->Handle);
		SetDebugName(level.VFramebuffer, "SceneBuffers.BlurLevels.VFramebuffer");
		glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, level.VTexture->Handle, 0);
		ThrowIfGLError("Creating SceneBuffers.BlurLevels.VFramebuffer failed");

		level.HFramebuffer = std::make_shared<GLFramebuffer>();
		glBindFramebuffer(GL_FRAMEBUFFER, level.HFramebuffer->Handle);
		SetDebugName(level.HFramebuffer, "SceneBuffers.BlurLevels.HFramebuffer");
		glFramebufferTexture(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, level.HTexture->Handle, 0);
		ThrowIfGLError("Creating SceneBuffers.BlurLevels.HFramebuffer failed");

		level.Width = bloomWidth;
		level.Height = bloomHeight;
	}
}

void GLRenderDevice::CreateScenePass()
{
	ScenePass.VertexShader = CreateVertexShader("ScenePass.VertexShader", "shaders/Scene.vert");
	ScenePass.FragmentShader = CreateFragmentShader("ScenePass.PixelShader", "shaders/Scene.frag");
	ScenePass.FragmentShaderAlphaTest = CreateFragmentShader("ScenePass.PixelShaderAlphaTest", "shaders/Scene.frag", { "ALPHATEST" });
	ScenePass.FragmentShaderDepthClear = CreateFragmentShader("ScenePass.PixelShaderDepthClear", "shaders/Scene.frag", { "DEPTHCLEAR" });
	ScenePass.ShaderProgram = CreateProgram("ScenePass.ShaderProgram", ScenePass.VertexShader, ScenePass.FragmentShader);
	ScenePass.ShaderProgramAlphaTest = CreateProgram("ScenePass.ShaderProgramAlphaTest", ScenePass.VertexShader, ScenePass.FragmentShaderAlphaTest);
	ScenePass.ShaderProgramDepthClear = CreateProgram("ScenePass.ShaderProgramDepthClear", ScenePass.VertexShader, ScenePass.FragmentShaderDepthClear);

	CreateSceneSamplers();

	for (int i = 0; i < 4; i++)
	{
		GLRasterizerDesc rasterizerDesc = {};
		rasterizerDesc.CullEnable = false;
		rasterizerDesc.FrontCounterClockwise = false;
		rasterizerDesc.DepthClipEnable = false; // Avoid clipping the weapon. The UE1 engine clips the geometry anyway.
		rasterizerDesc.MultisampleEnable = i == 1;
		rasterizerDesc.DepthBias = i > 1 ? -128 : 0;
		rasterizerDesc.SlopeScaledDepthBias = i > 1 ? -1.0f : 0;
		ScenePass.RasterizerState[i] = CreateRasterizerState(rasterizerDesc);
	}

	for (int i = 0; i < 33; i++)
	{
		GLBlendDesc blendDesc = {};
		blendDesc.IndependentBlendEnable = true;
		blendDesc.RenderTarget[0].BlendEnable = true;
		if (i < 32)
		{
			switch (i & 3)
			{
			case 0: // PF_Translucent
				blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].SrcBlend = GL_ONE;
				blendDesc.RenderTarget[0].SrcBlendAlpha = GL_ONE;
				blendDesc.RenderTarget[0].DestBlend = GL_ONE_MINUS_SRC_COLOR;
				blendDesc.RenderTarget[0].DestBlendAlpha = GL_ONE_MINUS_SRC_ALPHA;
				break;
			case 1: // PF_Modulated
				blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].SrcBlend = GL_DST_COLOR;
				blendDesc.RenderTarget[0].SrcBlendAlpha = GL_DST_ALPHA;
				blendDesc.RenderTarget[0].DestBlend = GL_SRC_COLOR;
				blendDesc.RenderTarget[0].DestBlendAlpha = GL_SRC_ALPHA;
				break;
			case 2: // PF_Highlighted
				blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].SrcBlend = GL_ONE;
				blendDesc.RenderTarget[0].SrcBlendAlpha = GL_ONE;
				blendDesc.RenderTarget[0].DestBlend = GL_ONE_MINUS_SRC_ALPHA;
				blendDesc.RenderTarget[0].DestBlendAlpha = GL_ONE_MINUS_SRC_ALPHA;
				break;
			case 3: // Opaque
				// Blending must really be off here: with blending enabled, even as ONE/ZERO, tile-based GPUs
				// (PowerVR, Mali, Adreno) treat every opaque surface as translucent. They then shade all layers
				// instead of only the visible one, and blend in the shader.
				blendDesc.RenderTarget[0].BlendEnable = false;
				blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
				blendDesc.RenderTarget[0].SrcBlend = GL_ONE;
				blendDesc.RenderTarget[0].SrcBlendAlpha = GL_ONE;
				blendDesc.RenderTarget[0].DestBlend = GL_ZERO;
				blendDesc.RenderTarget[0].DestBlendAlpha = GL_ZERO;
				break;
			}
			if (i & 4) // PF_Invisible
				blendDesc.RenderTarget[0].RenderTargetWriteMask = false;
			else
				blendDesc.RenderTarget[0].RenderTargetWriteMask = true;
		}
		else // PF_SubpixelFont
		{
			blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
			blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
			blendDesc.RenderTarget[0].SrcBlend = GL_CONSTANT_COLOR;
			blendDesc.RenderTarget[0].SrcBlendAlpha = GL_CONSTANT_ALPHA;
			blendDesc.RenderTarget[0].DestBlend = GL_ONE_MINUS_SRC_COLOR;
			blendDesc.RenderTarget[0].DestBlendAlpha = GL_ONE_MINUS_SRC_ALPHA;
			blendDesc.RenderTarget[0].RenderTargetWriteMask = true;
		}
		blendDesc.RenderTarget[1].BlendEnable = false;
		blendDesc.RenderTarget[1].RenderTargetWriteMask = true;
		ScenePass.Pipelines[i].BlendState = CreateBlendState(blendDesc);

		GLDepthStencilDesc depthStencilDesc = {};
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthFunc = GL_LEQUAL;
		if (i & 8) // PF_Occlude
			depthStencilDesc.DepthWriteMask = true;
		else
			depthStencilDesc.DepthWriteMask = false;

		depthStencilDesc.StencilEnable = true;
		depthStencilDesc.StencilMask = 0xff;
		depthStencilDesc.StencilFunc = GL_EQUAL;
		depthStencilDesc.StencilPassOp = GL_KEEP;
		depthStencilDesc.StencilFailOp = GL_KEEP;
		depthStencilDesc.StencilDepthFailOp = GL_KEEP;

		ScenePass.Pipelines[i].DepthStencilState = CreateDepthStencilState(depthStencilDesc);

		if ((i & 16) || i == 32) // PF_Masked or PF_SubpixelFont
			ScenePass.Pipelines[i].ShaderProgram = ScenePass.ShaderProgramAlphaTest.get();
		else
			ScenePass.Pipelines[i].ShaderProgram = ScenePass.ShaderProgram.get();

		ScenePass.Pipelines[i].PrimitiveTopology = GL_TRIANGLES;

		if ((i & 3) == 3 || i == 32)
		{
			ScenePass.Pipelines[i].RasterizerState[0] = ScenePass.RasterizerState[0].get();
			ScenePass.Pipelines[i].RasterizerState[1] = ScenePass.RasterizerState[1].get();
		}
		else
		{
			ScenePass.Pipelines[i].RasterizerState[0] = ScenePass.RasterizerState[2].get();
			ScenePass.Pipelines[i].RasterizerState[1] = ScenePass.RasterizerState[3].get();
		}

		ScenePass.TilePipelines[i] = ScenePass.Pipelines[i];
		ScenePass.TilePipelines[i].RasterizerState[0] = ScenePass.RasterizerState[0].get();
		ScenePass.TilePipelines[i].RasterizerState[1] = ScenePass.RasterizerState[1].get();
	}

	// Stencil pipelines
	for (int i = 0; i < 3; i++)
	{
		GLBlendDesc blendDesc = {};
		blendDesc.IndependentBlendEnable = true;
		blendDesc.RenderTarget[0].BlendEnable = false;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = 0;
		blendDesc.RenderTarget[1].BlendEnable = false;
		blendDesc.RenderTarget[1].RenderTargetWriteMask = 0;
		ScenePass.StencilPipelines[i].BlendState = CreateBlendState(blendDesc);

		GLDepthStencilDesc depthStencilDesc = {};
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthFunc = (i == 0) ? GL_LEQUAL : GL_ALWAYS;
		depthStencilDesc.DepthWriteMask = (i != 0);

		static const GLenum stencilOps[] = { GL_INCR, GL_DECR, GL_KEEP };
		depthStencilDesc.StencilEnable = true;
		depthStencilDesc.StencilMask = 0xff;
		depthStencilDesc.StencilFunc = GL_EQUAL;
		depthStencilDesc.StencilPassOp = stencilOps[i];
		depthStencilDesc.StencilFailOp = GL_KEEP;
		depthStencilDesc.StencilDepthFailOp = GL_KEEP;

		ScenePass.StencilPipelines[i].DepthStencilState = CreateDepthStencilState(depthStencilDesc);

		ScenePass.StencilPipelines[i].ShaderProgram = i < 2 ? ScenePass.ShaderProgram.get() : ScenePass.ShaderProgramDepthClear.get();
		ScenePass.StencilPipelines[i].PrimitiveTopology = GL_TRIANGLES;
		ScenePass.StencilPipelines[i].RasterizerState[0] = ScenePass.RasterizerState[0].get();
		ScenePass.StencilPipelines[i].RasterizerState[1] = ScenePass.RasterizerState[1].get();
	}

	// Line pipeline
	for (int i = 0; i < 2; i++)
	{
		GLBlendDesc blendDesc = {};
		blendDesc.IndependentBlendEnable = true;
		blendDesc.RenderTarget[0].BlendEnable = true;
		blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
		blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
		blendDesc.RenderTarget[0].SrcBlend = GL_ONE;
		blendDesc.RenderTarget[0].SrcBlendAlpha = GL_ONE;
		blendDesc.RenderTarget[0].DestBlend = GL_ONE_MINUS_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlendAlpha = GL_ONE_MINUS_SRC_ALPHA;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = true;
		blendDesc.RenderTarget[1].BlendEnable = false;
		blendDesc.RenderTarget[1].RenderTargetWriteMask = true;
		ScenePass.LinePipeline[i].BlendState = CreateBlendState(blendDesc);

		GLDepthStencilDesc depthStencilDesc = {};
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthFunc = GL_LEQUAL;
		depthStencilDesc.DepthWriteMask = true;
		ScenePass.LinePipeline[i].DepthStencilState = CreateDepthStencilState(depthStencilDesc);

		ScenePass.LinePipeline[i].ShaderProgram = ScenePass.ShaderProgram.get();
		ScenePass.LinePipeline[i].PrimitiveTopology = GL_LINES;

		if (i == 0)
		{
			ScenePass.LinePipeline[i].MinDepth = 0.0f;
			ScenePass.LinePipeline[i].MaxDepth = 0.1f;
		}
	}

	// Point pipeline
	for (int i = 0; i < 2; i++)
	{
		GLBlendDesc blendDesc = {};
		blendDesc.IndependentBlendEnable = true;
		blendDesc.RenderTarget[0].BlendEnable = true;
		blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
		blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
		blendDesc.RenderTarget[0].SrcBlend = GL_ONE;
		blendDesc.RenderTarget[0].SrcBlendAlpha = GL_ONE;
		blendDesc.RenderTarget[0].DestBlend = GL_ONE_MINUS_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlendAlpha = GL_ONE_MINUS_SRC_ALPHA;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = true;
		blendDesc.RenderTarget[1].BlendEnable = false;
		blendDesc.RenderTarget[1].RenderTargetWriteMask = true;
		ScenePass.PointPipeline[i].BlendState = CreateBlendState(blendDesc);

		GLDepthStencilDesc depthStencilDesc = {};
		depthStencilDesc.DepthEnable = true;
		depthStencilDesc.DepthFunc = GL_LEQUAL;
		depthStencilDesc.DepthWriteMask = true;
		ScenePass.PointPipeline[i].DepthStencilState = CreateDepthStencilState(depthStencilDesc);

		ScenePass.PointPipeline[i].ShaderProgram = ScenePass.ShaderProgram.get();
		ScenePass.PointPipeline[i].PrimitiveTopology = GL_TRIANGLES;

		if (i == 0)
		{
			ScenePass.PointPipeline[i].MinDepth = 0.0f;
			ScenePass.PointPipeline[i].MaxDepth = 0.1f;
		}
	}

	ScenePass.VertexBuffer = CreateBuffer(GL_ARRAY_BUFFER, GL_STREAM_DRAW, nullptr, SceneVertexBufferSize * sizeof(GLSceneVertex), "ScenePass.VertexBuffer");
	ScenePass.IndexBuffer = CreateBuffer(GL_ELEMENT_ARRAY_BUFFER, GL_STREAM_DRAW, nullptr, SceneIndexBufferSize * sizeof(uint32_t), "ScenePass.IndexBuffer");
	ScenePass.ConstantBuffer = CreateBuffer(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, nullptr, sizeof(GLScenePushConstants), "ScenePass.ConstantBuffer");

	ScenePass.InputLayout = std::make_shared<GLInputLayout>();
	glBindVertexArray(ScenePass.InputLayout->Handle);
	SetDebugName(ScenePass.InputLayout, "ScenePass.InputLayout");
	glBindBuffer(GL_ARRAY_BUFFER, ScenePass.VertexBuffer->Handle);
	glEnableVertexAttribArray(0);
	glVertexAttribIPointer(0, 1, GL_UNSIGNED_INT, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, Flags));
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, Position));
	glEnableVertexAttribArray(2);
	glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, TexCoord));
	glEnableVertexAttribArray(3);
	glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, TexCoord2));
	glEnableVertexAttribArray(4);
	glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, TexCoord3));
	glEnableVertexAttribArray(5);
	glVertexAttribPointer(5, 2, GL_FLOAT, GL_FALSE, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, TexCoord4));
	glEnableVertexAttribArray(6);
	glVertexAttribPointer(6, 4, GL_FLOAT, GL_FALSE, sizeof(GLSceneVertex), (const void*)offsetof(GLSceneVertex, Color));
	glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void GLRenderDevice::CreateSceneSamplers()
{
	for (int j = 0; j < 32; j++)
	{
	int i = j & 15;
	bool detail = j >= 16;
		auto& samplerObj = detail ? ScenePass.DetailSamplers[i] : ScenePass.Samplers[i];
		samplerObj = std::make_shared<GLSampler>();
		glBindSampler(0, samplerObj->Handle); // We must bind it before it actually exists. So stupid!
		SetDebugName(samplerObj, detail ? "ScenePass.DetailSamplers" : "ScenePass.Samplers");

		GLuint sampler = samplerObj->Handle;

		int dummyMipmapCount = (i >> 2) & 3;
		GLint addressmode = (i & 2) ? GL_MIRROR_CLAMP_TO_EDGE : GL_REPEAT;

#if 0
		glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, (i & 1) ? GL_NEAREST : GL_LINEAR);
		glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, (i & 1) ? GL_NEAREST : GL_LINEAR);
#else
		// SE_GL_TRILINEAR=0 / SE_GL_DETAIL_TRILINEAR=0: the nearest mip level (as UT's own renderers do by
		// default, UseTrilinear=False). Trilinear filtering is two texture lookups on the PowerVR.
		static const bool trilinear = []() { const char* e = std::getenv("SE_GL_TRILINEAR"); return !e || std::atoi(e) != 0; }();
		static const bool detailTrilinear = []() { const char* e = std::getenv("SE_GL_DETAIL_TRILINEAR"); return e ? std::atoi(e) != 0 : trilinear; }();
		GLint linearMin = (detail ? detailTrilinear : trilinear) ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST;
		glSamplerParameteri(sampler, GL_TEXTURE_MIN_FILTER, (i & 1) ? GL_NEAREST_MIPMAP_NEAREST : linearMin);
		glSamplerParameteri(sampler, GL_TEXTURE_MAG_FILTER, (i & 1) ? GL_NEAREST : GL_LINEAR);
		static const float anisotropy = []() {
			const char* env = std::getenv("SE_GL_ANISOTROPY");
			return env ? std::max((float)std::atof(env), 1.0f) : 8.0f;
		}();
		// Detail textures are a fine noise layer that fades out within ~760 units, so high anisotropy is not
		// visible on them. On the PowerVR anisotropic detail sampling cost ~6k of ~43k GPU ticks per frame in
		// DM-Deck16 (x8 vs x2; x2 costs the same as x1), so cap it there.
		static const float detailAnisotropy = []() {
			const char* env = std::getenv("SE_GL_DETAIL_ANISOTROPY");
			if (env)
				return std::max((float)std::atof(env), 1.0f);
			const char* renderer = (const char*)glGetString(GL_RENDERER);
			bool powervr = renderer && (strstr(renderer, "PowerVR") || strstr(renderer, "powervr"));
			return powervr ? std::min(anisotropy, 2.0f) : anisotropy;
		}();
		float aniso = detail ? detailAnisotropy : anisotropy;
		if ((i & 1) == 0 && aniso > 1.0f)
			glSamplerParameterf(sampler, GL_TEXTURE_MAX_ANISOTROPY_EXT, aniso); // To do: we should check for this extension
#endif
		glSamplerParameteri(sampler, GL_TEXTURE_WRAP_S, addressmode);
		glSamplerParameteri(sampler, GL_TEXTURE_WRAP_T, addressmode);
		glSamplerParameteri(sampler, GL_TEXTURE_WRAP_R, addressmode);
		glSamplerParameterf(sampler, GL_TEXTURE_MIN_LOD, (float)dummyMipmapCount);
		glSamplerParameterf(sampler, GL_TEXTURE_LOD_BIAS, (float)dummyMipmapCount + LODBias);

		ThrowIfGLError("Could not create sampler");
	}

	ScenePass.LODBias = LODBias;
}

void GLRenderDevice::ReleaseSceneSamplers()
{
	for (auto& sampler : ScenePass.Samplers)
	{
		sampler.reset();
	}
	for (auto& sampler : ScenePass.DetailSamplers)
	{
		sampler.reset();
	}
	ScenePass.LODBias = 0.0f;
}

void GLRenderDevice::UpdateLODBias()
{
	if (ScenePass.LODBias != LODBias)
	{
		ReleaseSceneSamplers();
		CreateSceneSamplers();
	}
}

void GLRenderDevice::ReleaseScenePass()
{
	ScenePass.VertexShader.reset();
	ScenePass.InputLayout.reset();
	ScenePass.VertexBuffer.reset();
	ScenePass.IndexBuffer.reset();
	ScenePass.ConstantBuffer.reset();
	ScenePass.RasterizerState[0].reset();
	ScenePass.RasterizerState[1].reset();
	ScenePass.RasterizerState[2].reset();
	ScenePass.RasterizerState[3].reset();
	SpecializedPrograms.clear();
	ScenePass.ShaderProgram.reset();
	ScenePass.ShaderProgramAlphaTest.reset();
	ScenePass.ShaderProgramDepthClear.reset();
	ReleaseSceneSamplers();
	for (auto& pipeline : ScenePass.Pipelines)
	{
		pipeline.BlendState.reset();
		pipeline.DepthStencilState.reset();
	}
	for (auto& pipeline : ScenePass.TilePipelines)
	{
		pipeline.BlendState.reset();
		pipeline.DepthStencilState.reset();
	}
	for (auto& pipeline : ScenePass.StencilPipelines)
	{
		pipeline.BlendState.reset();
		pipeline.DepthStencilState.reset();
	}
	for (int i = 0; i < 2; i++)
	{
		ScenePass.LinePipeline[i].BlendState.reset();
		ScenePass.LinePipeline[i].DepthStencilState.reset();
		ScenePass.PointPipeline[i].BlendState.reset();
		ScenePass.PointPipeline[i].DepthStencilState.reset();
	}
}

void GLRenderDevice::ReleaseBloomPass()
{
	BloomPass.Extract.reset();
	BloomPass.Combine.reset();
	BloomPass.BlurVertical.reset();
	BloomPass.BlurHorizontal.reset();
	BloomPass.ConstantBuffer.reset();
	BloomPass.AdditiveBlendState.reset();
}

void GLRenderDevice::ReleasePresentPass()
{
	PresentPass.PPStepLayout.reset();
	PresentPass.PPStep.reset();
	PresentPass.PPStepVertexBuffer.reset();
	PresentPass.HitResolve.reset();
	for (auto& shader : PresentPass.Present) shader.reset();
	PresentPass.PresentConstantBuffer.reset();
	PresentPass.DitherTexture.reset();
	PresentPass.BlendState.reset();
	PresentPass.DepthStencilState.reset();
	PresentPass.RasterizerState.reset();
}

void GLRenderDevice::ReleaseSceneBuffers()
{
	SceneBuffers.Framebuffer.reset();
	SceneBuffers.HitFramebuffer.reset();
	SceneBuffers.PPHitFramebuffer.reset();
	for (int i = 0; i < 2; i++)
	{
		SceneBuffers.PPFramebuffer[i].reset();
		SceneBuffers.PPImage[i].reset();
	}
	SceneBuffers.ColorBuffer.reset();
	SceneBuffers.StagingHitBuffer.reset();
	SceneBuffers.PPHitBuffer.reset();
	SceneBuffers.HitBuffer.reset();
	SceneBuffers.DepthBuffer.reset();
	for (PPBlurLevel& level : SceneBuffers.BlurLevels)
	{
		level.VTexture.reset();
		level.VFramebuffer.reset();
		level.HTexture.reset();
		level.HFramebuffer.reset();
	}
}

GLRenderDevice::ScenePipelineState* GLRenderDevice::GetPipeline(uint32_t PolyFlags, bool tile)
{
	int index;
	if (PolyFlags & PF_Translucent)
	{
		index = 0;
	}
	else if (PolyFlags & PF_Modulated)
	{
		index = 1;
	}
	else if (PolyFlags & PF_Highlighted)
	{
		index = 2;
	}
	else
	{
		index = 3;
	}

	if (PolyFlags & PF_Invisible)
	{
		index |= 4;
	}
	if (PolyFlags & PF_Occlude)
	{
		index |= 8;
	}
	if (PolyFlags & PF_Masked)
	{
		index |= 16;
	}

	if (PolyFlags == PF_SubpixelFont)
	{
		index = 32;
	}

	return tile ? &ScenePass.TilePipelines[index]  :&ScenePass.Pipelines[index];
}

void GLRenderDevice::RunBloomPass()
{
	GLTexture2D* srvs[1] = {};

	float blurAmount = 0.6f + BloomAmount * (1.9f / 255.0f);
	GLBloomPushConstants pushconstants;
	ComputeBlurSamples(7, blurAmount, pushconstants.SampleWeights);

	SetBufferData(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, BloomPass.ConstantBuffer.get(), &pushconstants, sizeof(GLBloomPushConstants));

	GLBuffer* cbs[1] = { BloomPass.ConstantBuffer.get() };
	glBindVertexArray(PresentPass.PPStepLayout->Handle);
	SetRasterizerState(PresentPass.RasterizerState.get());
	SetUniformBuffers(0, 1, cbs);
	SetDepthStencilState(PresentPass.DepthStencilState.get(), 0);
	SetBlendState(PresentPass.BlendState.get());

	GLViewport viewport = {};
	viewport.MaxDepth = 1.0f;

	// Extract overbright pixels that we want to bloom:
	viewport.Width = (float)SceneBuffers.BlurLevels[0].Width;
	viewport.Height = (float)SceneBuffers.BlurLevels[0].Height;

	srvs[0] = SceneBuffers.PPImage[0].get();
	glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.BlurLevels[0].VFramebuffer->Handle);
	glDrawBuffer(GL_COLOR_ATTACHMENT0);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glUseProgram(BloomPass.ExtractProgram->Handle);
	SetViewport(viewport);
	SetTextures(0, 1, srvs);
	glDrawArrays(GL_TRIANGLES, 0, 6);

	// Blur and downscale:
	for (int i = 0; i < SceneBuffers.NumBloomLevels - 1; i++)
	{
		auto& blevel = SceneBuffers.BlurLevels[i];
		auto& next = SceneBuffers.BlurLevels[i + 1];

		viewport.Width = (float)blevel.Width;
		viewport.Height = (float)blevel.Height;
		SetViewport(viewport);
		BlurStep(blevel.VTexture.get(), blevel.HFramebuffer.get(), false);
		BlurStep(blevel.HTexture.get(), blevel.VFramebuffer.get(), true);

		// Linear downscale:
		viewport.Width = (float)next.Width;
		viewport.Height = (float)next.Height;
		srvs[0] = blevel.VTexture.get();

		glBindFramebuffer(GL_FRAMEBUFFER, next.VFramebuffer->Handle);
		glDrawBuffer(GL_COLOR_ATTACHMENT0);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		glUseProgram(BloomPass.CombineProgram->Handle);
		SetViewport(viewport);
		SetTextures(0, 1, srvs);
		glDrawArrays(GL_TRIANGLES, 0, 6);
	}

	// Blur and upscale:
	for (int i = SceneBuffers.NumBloomLevels - 1; i > 0; i--)
	{
		auto& blevel = SceneBuffers.BlurLevels[i];
		auto& next = SceneBuffers.BlurLevels[i - 1];

		viewport.Width = (float)blevel.Width;
		viewport.Height = (float)blevel.Height;
		SetViewport(viewport);
		BlurStep(blevel.VTexture.get(), blevel.HFramebuffer.get(), false);
		BlurStep(blevel.HTexture.get(), blevel.VFramebuffer.get(), true);

		// Linear upscale:
		viewport.Width = (float)next.Width;
		viewport.Height = (float)next.Height;
		srvs[0] = blevel.VTexture.get();
		glBindFramebuffer(GL_FRAMEBUFFER, next.VFramebuffer->Handle);
		glDrawBuffer(GL_COLOR_ATTACHMENT0);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		glUseProgram(BloomPass.CombineProgram->Handle);
		SetViewport(viewport);
		SetTextures(0, 1, srvs);
		glDrawArrays(GL_TRIANGLES, 0, 6);
	}

	viewport.Width = (float)SceneBuffers.BlurLevels[0].Width;
	viewport.Height = (float)SceneBuffers.BlurLevels[0].Height;
	SetViewport(viewport);
	BlurStep(SceneBuffers.BlurLevels[0].VTexture.get(), SceneBuffers.BlurLevels[0].HFramebuffer.get(), false);
	BlurStep(SceneBuffers.BlurLevels[0].HTexture.get(), SceneBuffers.BlurLevels[0].VFramebuffer.get(), true);

	// Add bloom back to scene post process texture:
	viewport.Width = (float)SceneBuffers.Width;
	viewport.Height = (float)SceneBuffers.Height;
	srvs[0] = SceneBuffers.BlurLevels[0].VTexture.get();
	glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.PPFramebuffer[0]->Handle);
	glDrawBuffer(GL_COLOR_ATTACHMENT0);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glUseProgram(BloomPass.CombineProgram->Handle);
	SetBlendState(BloomPass.AdditiveBlendState.get());
	SetViewport(viewport);
	SetTextures(0, 1, srvs);
	glDrawArrays(GL_TRIANGLES, 0, 6);
}

void GLRenderDevice::BlurStep(GLTexture2D* input, GLFramebuffer* output, bool vertical)
{
	glBindFramebuffer(GL_FRAMEBUFFER, output->Handle);
	glDrawBuffer(GL_COLOR_ATTACHMENT0);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glUseProgram(vertical ? BloomPass.BlurVerticalProgram->Handle : BloomPass.BlurHorizontalProgram->Handle);
	SetTextures(0, 1, &input);
	glDrawArrays(GL_TRIANGLES, 0, 6);
}

float GLRenderDevice::ComputeBlurGaussian(float n, float theta) // theta = Blur Amount
{
	return (float)((1.0f / std::sqrt(2 * 3.14159265359f * theta)) * std::exp(-(n * n) / (2.0f * theta * theta)));
}

void GLRenderDevice::ComputeBlurSamples(int sampleCount, float blurAmount, float* sampleWeights)
{
	sampleWeights[0] = ComputeBlurGaussian(0, blurAmount);

	float totalWeights = sampleWeights[0];

	for (int i = 0; i < sampleCount / 2; i++)
	{
		float weight = ComputeBlurGaussian(i + 1.0f, blurAmount);

		sampleWeights[i * 2 + 1] = weight;
		sampleWeights[i * 2 + 2] = weight;

		totalWeights += weight * 2;
	}

	for (int i = 0; i < sampleCount; i++)
	{
		sampleWeights[i] /= totalWeights;
	}
}

void GLRenderDevice::CreateBloomPass()
{
	BloomPass.Extract = CreateFragmentShader("BloomPass.Extract", "shaders/BloomExtract.frag");
	BloomPass.ExtractProgram = CreateProgram("BloomPass.ExtractProgram", PresentPass.PPStep, BloomPass.Extract);
	BloomPass.Combine = CreateFragmentShader("BloomPass.Combine", "shaders/BloomCombine.frag");
	BloomPass.CombineProgram = CreateProgram("BloomPass.CombineProgram", PresentPass.PPStep, BloomPass.Combine);
	BloomPass.BlurVertical = CreateFragmentShader("BloomPass.BlurVertical", "shaders/Blur.frag", { "BLUR_VERTICAL" });
	BloomPass.BlurVerticalProgram = CreateProgram("BloomPass.BlurVerticalProgram", PresentPass.PPStep, BloomPass.BlurVertical);
	BloomPass.BlurHorizontal = CreateFragmentShader("BloomPass.BlurHorizontal", "shaders/Blur.frag", { "BLUR_HORIZONTAL" });
	BloomPass.BlurHorizontalProgram = CreateProgram("BloomPass.BlurHorizontalProgram", PresentPass.PPStep, BloomPass.BlurHorizontal);

	BloomPass.ConstantBuffer = CreateBuffer(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, nullptr, sizeof(GLBloomPushConstants), "BloomPass.ConstantBuffer");

	GLBlendDesc blendDesc = {};
	blendDesc.RenderTarget[0].RenderTargetWriteMask = true;
	blendDesc.RenderTarget[0].BlendEnable = true;
	blendDesc.RenderTarget[0].BlendOp = GL_FUNC_ADD;
	blendDesc.RenderTarget[0].BlendOpAlpha = GL_FUNC_ADD;
	blendDesc.RenderTarget[0].SrcBlend = GL_ONE;
	blendDesc.RenderTarget[0].SrcBlendAlpha = GL_ONE;
	blendDesc.RenderTarget[0].DestBlend = GL_ONE;
	blendDesc.RenderTarget[0].DestBlendAlpha = GL_ONE;
	BloomPass.AdditiveBlendState = CreateBlendState(blendDesc);
}

void GLRenderDevice::CreatePresentPass()
{
	std::vector<vec2> positions =
	{
		vec2(-1.0, -1.0),
		vec2( 1.0, -1.0),
		vec2(-1.0,  1.0),
		vec2(-1.0,  1.0),
		vec2( 1.0, -1.0),
		vec2( 1.0,  1.0)
	};

	PresentPass.PPStepVertexBuffer = CreateBuffer(GL_ARRAY_BUFFER, GL_STATIC_DRAW, positions.data(), positions.size() * sizeof(vec2), "PresentPass.PPStepVertexBuffer");
	PresentPass.PresentConstantBuffer = CreateBuffer(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, nullptr, sizeof(GLPresentPushConstants), "PresentPass.PresentConstantBuffer");

	PresentPass.PPStepLayout = std::make_shared<GLInputLayout>();
	glBindVertexArray(PresentPass.PPStepLayout->Handle);
	SetDebugName(PresentPass.PPStepLayout, "PresentPass.PPStepLayout");
	glBindBuffer(GL_ARRAY_BUFFER, PresentPass.PPStepVertexBuffer->Handle);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(vec2), (const void*)offsetof(vec2, x));
	glBindBuffer(GL_ARRAY_BUFFER, 0);

	PresentPass.PPStep = CreateVertexShader("PresentPass.PPStep", "shaders/PPStep.vert");

	static const char* transferFunctions[2] = { nullptr, "HDR_MODE" };
	static const char* gammaModes[2] = { "GAMMA_MODE_D3D9", "GAMMA_MODE_XOPENGL" };
	static const char* colorModes[4] = { nullptr, "COLOR_CORRECT_MODE0", "COLOR_CORRECT_MODE1", "COLOR_CORRECT_MODE2" };
	for (int i = 0; i < 32; i++)
	{
		std::vector<std::string> defines;
		if (transferFunctions[i & 1]) defines.push_back(transferFunctions[i & 1]);
		// Bit 16: gamma exponent exactly 1 (UT's default brightness in the D3D9 gamma mode), skip the pow()
		if (i & 16) defines.push_back("GAMMA_IDENTITY");
		if (gammaModes[(i >> 1) & 1]) defines.push_back(gammaModes[(i >> 1) & 1]);
		if (colorModes[(i >> 2) & 3]) defines.push_back(colorModes[(i >> 2) & 3]);
		// Dithering spreads the precision of a float scene buffer over the 8-bit output; an 8-bit scene buffer
		// has nothing to spread, and the extra texture read costs a lot on slow GPUs.
		if (SceneColorFormat(false) == GL_RGBA8) defines.push_back("NO_DITHER");

		PresentPass.Present[i] = CreateFragmentShader("PresentPass.Present", "shaders/Present.frag", defines);
		PresentPass.PresentProgram[i] = CreateProgram("PresentPass.PresentProgram", PresentPass.PPStep, PresentPass.Present[i]);
	}

	// To do: vulkan device didn't have this. Figure out why (maybe we don't need it for OpenGL? can we do like the vulkan device does?
	//PresentPass.HitResolve = CreateFragmentShader("PresentPass.HitResolve", "shaders/HitResolve.frag");
	//PresentPass.HitResolveProgram = CreateProgram("PresentPass.HitResolveProgram", PresentPass.PPStep, PresentPass.HitResolve);

	static const float ditherdata[64] =
	{
		.0078125, .2578125, .1328125, .3828125, .0234375, .2734375, .1484375, .3984375,
		.7578125, .5078125, .8828125, .6328125, .7734375, .5234375, .8984375, .6484375,
		.0703125, .3203125, .1953125, .4453125, .0859375, .3359375, .2109375, .4609375,
		.8203125, .5703125, .9453125, .6953125, .8359375, .5859375, .9609375, .7109375,
		.0390625, .2890625, .1640625, .4140625, .0546875, .3046875, .1796875, .4296875,
		.7890625, .5390625, .9140625, .6640625, .8046875, .5546875, .9296875, .6796875,
		.1015625, .3515625, .2265625, .4765625, .1171875, .3671875, .2421875, .4921875,
		.8515625, .6015625, .9765625, .7265625, .8671875, .6171875, .9921875, .7421875
	};

	PresentPass.DitherTexture = std::make_shared<GLTexture>();
	glBindTexture(GL_TEXTURE_2D, PresentPass.DitherTexture->Handle);
	SetDebugName(PresentPass.DitherTexture, "PresentPass.DitherTexture");
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, 8, 8, 0, GL_RED, GL_FLOAT, ditherdata);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	// A dither pattern is read texel by texel; 32-bit float textures can't be filtered on every GPU anyway.
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	ThrowIfGLError("CreateTexture2D(DitherTexture) failed");

	GLBlendDesc blendDesc = {};
	blendDesc.RenderTarget[0].RenderTargetWriteMask = true;
	PresentPass.BlendState = CreateBlendState(blendDesc);

	GLDepthStencilDesc depthStencilDesc = {};
	depthStencilDesc.DepthFunc = GL_ALWAYS;
	PresentPass.DepthStencilState = CreateDepthStencilState(depthStencilDesc);

	GLRasterizerDesc rasterizerDesc = {};
	rasterizerDesc.CullEnable = false;
	PresentPass.RasterizerState = CreateRasterizerState(rasterizerDesc);
}

void GLRenderDevice::Flush(bool AllowPrecache)
{
	DrawBatches();
	ClearTextureCache();

	if (AllowPrecache && UsePrecache)
		PrecacheOnFlip = 1;
}

void GLRenderDevice::MapVertices(bool nextBuffer)
{
	if (nextBuffer)
	{
		GLSceneVertexPos = 0;
		SceneIndexPos = 0;
		Stats.BuffersUsed++;
	}

	// A streaming buffer that's been filled right up to its last slot has zero room left.
	// glMapBufferRange with a length of 0 is invalid (GL_INVALID_OPERATION, returns null),
	// so treat "no room left" the same as "need a fresh buffer" instead of ever attempting that.
	if (GLSceneVertexPos >= SceneVertexBufferSize)
	{
		GLSceneVertexPos = 0;
		nextBuffer = true;
	}
	if (SceneIndexPos >= SceneIndexBufferSize)
	{
		SceneIndexPos = 0;
		nextBuffer = true;
	}

	if (!SceneVertices)
	{
		glBindBuffer(GL_ARRAY_BUFFER, ScenePass.VertexBuffer->Handle);
		if (nextBuffer)
			glBufferData(GL_ARRAY_BUFFER, SceneVertexBufferSize * sizeof(GLSceneVertex), nullptr, GL_STREAM_DRAW); // Should we use GL_MAP_INVALIDATE_BUFFER_BIT here instead? OpenGL truly sucked.
		SceneVertices = (GLSceneVertex*)glMapBufferRange(GL_ARRAY_BUFFER, GLSceneVertexPos * sizeof(GLSceneVertex), (SceneVertexBufferSize - GLSceneVertexPos) * sizeof(GLSceneVertex), GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
		SceneVertices -= GLSceneVertexPos; // Draw code assumes the pointer is relative to the start of the buffer, even if we never touch that part
		if (!SceneVertices)
			throw std::runtime_error("Could not map ScenePass.VertexBuffer");
	}

	if (!SceneIndexes)
	{
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ScenePass.IndexBuffer->Handle);
		if (nextBuffer)
			glBufferData(GL_ELEMENT_ARRAY_BUFFER, SceneIndexBufferSize * sizeof(uint32_t), nullptr, GL_STREAM_DRAW); // Should we use GL_MAP_INVALIDATE_BUFFER_BIT here instead? OpenGL truly sucked.
		SceneIndexes = (uint32_t*)glMapBufferRange(GL_ELEMENT_ARRAY_BUFFER, SceneIndexPos * sizeof(uint32_t), (SceneIndexBufferSize - SceneIndexPos) * sizeof(uint32_t), GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_RANGE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
		SceneIndexes -= SceneIndexPos; // Draw code assumes the pointer is relative to the start of the buffer, even if we never touch that part
		if (!SceneIndexes)
			throw std::runtime_error("Could not map ScenePass.SceneIndexes");
	}
}

void GLRenderDevice::UnmapVertices()
{
	if (SceneVertices)
	{
		glBindBuffer(GL_ARRAY_BUFFER, ScenePass.VertexBuffer->Handle);
		glUnmapBuffer(GL_ARRAY_BUFFER);
		SceneVertices = nullptr;
		ThrowIfGLError("Could not unmap ScenePass.VertexBuffer");
	}

	if (SceneIndexes)
	{
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ScenePass.IndexBuffer->Handle);
		glUnmapBuffer(GL_ELEMENT_ARRAY_BUFFER);
		ThrowIfGLError("Could not unmap ScenePass.IndexBuffer");
		SceneIndexes = nullptr;
	}
}

void GLRenderDevice::Lock(vec4 InFlashScale, vec4 InFlashFog, vec4 ScreenClear, uint8_t* InHitData, int* InHitSize)
{
	if (Viewport->GetNativePixelWidth() != CurrentSizeX || Viewport->GetNativePixelHeight() != CurrentSizeY)
	{
		if (!SetRes(Viewport->GetNativePixelWidth(), Viewport->GetNativePixelHeight(), CurrentFullscreen))
		{
			Exception::Throw("Could not resize GLRenderDevice");
		}
	}

	nulltex = Textures->GetNullTexture();

	int wantedBufferCount = UseVSync ? 2 : 3;
	if (BufferCount != wantedBufferCount)
	{
		BufferCount = wantedBufferCount;
	}

	if (CurrentSizeX && CurrentSizeY)
	{
		try
		{
			static const float renderScale = []() {
				const char* env = std::getenv("SE_RENDER_SCALE");
				return env ? clamp((float)std::atof(env), 0.25f, 1.0f) : 1.0f;
			}();
			RenderScale = renderScale;
			ResizeSceneBuffers(std::max((int)std::round(CurrentSizeX * RenderScale), 1), std::max((int)std::round(CurrentSizeY * RenderScale), 1), GetSettingsMultisample());
		}
		catch (const std::exception& e)
		{
			LogMessage(std::string("Could not resize scene buffers: ") + e.what());
			static bool reported = false;
			if (!reported)
				fprintf(stderr, "[GL] Could not resize scene buffers: %s\n", e.what());
			reported = true;
			return;
		}
	}

	static const bool logFps = std::getenv("SE_LOG_FPS") != nullptr;
	if (logFps)
	{
		static int lastUploads = 0, lastRectUploads = 0;
		glFrameCounters.uploads += Stats.Uploads - lastUploads;
		glFrameCounters.rectUploads += Stats.RectUploads - lastRectUploads;
		lastUploads = Stats.Uploads;
		lastRectUploads = Stats.RectUploads;
		if (++glFrameCounters.frames == 30)
		{
			int n = glFrameCounters.frames;
			fprintf(stderr, "[GLFrame] per frame: flushes %d (empty %d), draws %d, ubo updates %d, uploads %d, rect uploads %d, swap %.1f ms\n",
				glFrameCounters.flushes / n, glFrameCounters.emptyFlushes / n, glFrameCounters.draws / n, glFrameCounters.ubo / n, glFrameCounters.uploads / n, glFrameCounters.rectUploads / n, glFrameCounters.swapMs / n);
			glFrameCounters = {};
		}
	}

	HitData = InHitData;
	HitSize = InHitSize;

	// Everything up to the present pass draws into the scene buffers.
	ViewportScale = SceneBuffers.Width != CurrentSizeX ? (float)SceneBuffers.Width / CurrentSizeX : 1.0f;

	FlashScale = InFlashScale;
	FlashFog = InFlashFog;

	float color[4] = { ScreenClear.x, ScreenClear.y, ScreenClear.z, ScreenClear.w };
	float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	DrawToBackBuffer = !InHitData && CanDrawToBackBuffer();
	if (DrawToBackBuffer)
	{
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDrawBuffer(GL_BACK);
	}
	else
	{
		glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.Framebuffer->Handle);
		// The hit buffer is only needed when the caller asks for hit data (the editor). Without it, don't write
		// it: a second full-screen render target costs a lot of bandwidth on tile-based GPUs.
		GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, InHitData ? GL_COLOR_ATTACHMENT1 : GL_NONE };
		glDrawBuffers(2, bufs);
	}

	GLViewport viewport = {};
	viewport.Width = (float)CurrentSizeX;
	viewport.Height = (float)CurrentSizeY;
	viewport.MaxDepth = 1.0f;
	SetViewport(viewport);

	glDisable(GL_BLEND);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	glDepthMask(GL_TRUE);
	glEnable(GL_DEPTH_TEST);
	glEnable(GL_STENCIL_TEST);

	glClearColor(color[0], color[1], color[2], color[3]);
	glClearDepth(1.0f);
	glClearStencil(0);
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ScenePass.IndexBuffer->Handle);
	glBindVertexArray(ScenePass.InputLayout->Handle);

	GLBuffer* cbs[1] = { ScenePass.ConstantBuffer.get() };
	SetUniformBuffers(0, 1, cbs);

	MapVertices(true);

	SceneConstants.HitIndex = 0;
	ForceHitIndex = -1;

	IsLocked = true;

	ThrowIfGLError("Lock failed");
}

GLPresentPushConstants GLRenderDevice::GetGLPresentPushConstants()
{
	GLPresentPushConstants pushconstants;
	pushconstants.HdrScale = 0.8f + HdrScale * (3.0f / 255.0f);
	if (IsOrtho)
	{
		pushconstants.GammaCorrection = { 1.0f };
		pushconstants.Contrast = 1.0f;
		pushconstants.Saturation = 1.0f;
		pushconstants.Brightness = 0.0f;
	}
	else
	{
		float brightness = clamp(Brightness * 2.0f, 0.05f, 2.99f);

		if (GammaMode == 0)
		{
			float invGammaRed = 1.0f / std::max(brightness + GammaOffset + GammaOffsetRed, 0.001f);
			float invGammaGreen = 1.0f / std::max(brightness + GammaOffset + GammaOffsetGreen, 0.001f);
			float invGammaBlue = 1.0f / std::max(brightness + GammaOffset + GammaOffsetBlue, 0.001f);
			pushconstants.GammaCorrection = vec4(invGammaRed, invGammaGreen, invGammaBlue, 0.0f);
		}
		else
		{
			float invGammaRed = (GammaOffset + GammaOffsetRed + 2.0f) > 0.0f ? 1.0f / (GammaOffset + GammaOffsetRed + 1.0f) : 1.0f;
			float invGammaGreen = (GammaOffset + GammaOffsetGreen + 2.0f) > 0.0f ? 1.0f / (GammaOffset + GammaOffsetGreen + 1.0f) : 1.0f;
			float invGammaBlue = (GammaOffset + GammaOffsetBlue + 2.0f) > 0.0f ? 1.0f / (GammaOffset + GammaOffsetBlue + 1.0f) : 1.0f;
			pushconstants.GammaCorrection = vec4(invGammaRed, invGammaGreen, invGammaBlue, brightness);
		}

		// pushconstants.Contrast = clamp(Contrast, 0.1f, 3.f);
		if (Contrast >= 128)
		{
			pushconstants.Contrast = 1.0f + (Contrast - 128) / 127.0f * 3.0f;
		}
		else
		{
			pushconstants.Contrast = std::max(Contrast / 128.0f, 0.1f);
		}

		// pushconstants.Saturation = clamp(Saturation, -1.0f, 1.0f);
		pushconstants.Saturation = 1.0f - 2.0f * (255 - Saturation) / 255.0f;

		// pushconstants.Brightness = clamp(LinearBrightness, -1.8f, 1.8f);
		if (LinearBrightness >= 128)
		{
			pushconstants.Brightness = (LinearBrightness - 128) / 127.0f * 1.8f;
		}
		else
		{
			pushconstants.Brightness = (128 - LinearBrightness) / 128.0f * -1.8f;
		}
	}
	return pushconstants;
}

// Without MSAA and bloom the present pass can read the scene colour buffer itself: copying it to
// PPImage[0] first costs a full extra pass over the screen. SE_GL_PRESENT_BLIT=1 keeps the copy.
bool GLRenderDevice::PresentFromSceneBuffer() const
{
	static const bool forceBlit = std::getenv("SE_GL_PRESENT_BLIT") != nullptr;
	return !forceBlit && SceneBuffers.Multisample <= 1 && !Bloom;
}

bool GLRenderDevice::CanDrawToBackBuffer() const
{
	static const bool enabled = []() { const char* e = std::getenv("SE_GL_DIRECT"); return !e || std::atoi(e) != 0; }();
	if (!enabled || !PresentFromSceneBuffer() || SceneBuffers.Width != CurrentSizeX || SceneBuffers.Height != CurrentSizeY)
		return false;
	GLPresentPushConstants pc = const_cast<GLRenderDevice*>(this)->GetGLPresentPushConstants();
	return !ActiveHdr && GammaMode == 0 && pc.Brightness == 0.0f && pc.Contrast == 1.0f && pc.Saturation == 1.0f &&
		pc.GammaCorrection.x == 1.0f && pc.GammaCorrection.y == 1.0f && pc.GammaCorrection.z == 1.0f;
}

// The scene buffer holds the frame upside down (the present pass flips it). Drawing into the back
// buffer directly, the clip space y is flipped instead.
void GLRenderDevice::UploadSceneConstants()
{
	if (!DrawToBackBuffer)
	{
		SetBufferData(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, ScenePass.ConstantBuffer.get(), &SceneConstants, sizeof(GLScenePushConstants));
		return;
	}
	GLScenePushConstants flipped = SceneConstants;
	mat4 flipY = mat4::scale(1.0f, -1.0f, 1.0f);
	flipped.ObjectToProjection = flipY * SceneConstants.ObjectToProjection;
	SetBufferData(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, ScenePass.ConstantBuffer.get(), &flipped, sizeof(GLScenePushConstants));
}

GLTexture2D* GLRenderDevice::PresentSource() const
{
	return PresentFromSceneBuffer() ? SceneBuffers.ColorBuffer.get() : SceneBuffers.PPImage[0].get();
}

void GLRenderDevice::Unlock(bool Blit)
{
	if (!IsLocked) // Don't trust the engine.
		return;

	DrawBatches();
	UnmapVertices();

	ThrowIfGLError("Drawing failed");

	Batch.SceneIndexStart = 0;
	GLSceneVertexPos = 0;
	SceneIndexPos = 0;

	if (Blit)
	{
		// The frame is drawn: its depth and stencil values aren't needed anymore. Without this a tiler
		// writes the whole depth/stencil buffer to memory at the end of the scene pass.
		static const bool keepDepth = std::getenv("SE_GL_KEEP_DEPTH") != nullptr;
		if (!keepDepth && !HitData)
		{
			if (DrawToBackBuffer)
			{
				glBindFramebuffer(GL_FRAMEBUFFER, 0);
				const GLenum attachments[] = { GL_DEPTH, GL_STENCIL };
				glInvalidateFramebuffer(GL_FRAMEBUFFER, 2, attachments);
			}
			else
			{
				glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.Framebuffer->Handle);
				const GLenum attachments[] = { GL_DEPTH_STENCIL_ATTACHMENT };
				glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, attachments);
			}
		}

		if (!PresentFromSceneBuffer())
		{
			glBindFramebuffer(GL_READ_FRAMEBUFFER, SceneBuffers.Framebuffer->Handle);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, SceneBuffers.PPFramebuffer[0]->Handle);
			glDrawBuffer(GL_COLOR_ATTACHMENT0);
			glReadBuffer(GL_COLOR_ATTACHMENT0);
			glBlitFramebuffer(0, 0, SceneBuffers.Width, SceneBuffers.Height, 0, 0, SceneBuffers.Width, SceneBuffers.Height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		}
		ViewportScale = 1.0f;

		if (Bloom)
		{
			RunBloomPass();
		}

		if (!DrawToBackBuffer) // else the frame is already in the back buffer
		{
			GLPresentPushConstants pushconstants = GetGLPresentPushConstants();

			// Select present shader based on what the user is actually using
			int presentShader = 0;
			if (ActiveHdr) presentShader |= 1;
			if (GammaMode == 1) presentShader |= 2;
			if (pushconstants.Brightness != 0.0f || pushconstants.Contrast != 1.0f || pushconstants.Saturation != 1.0f) presentShader |= (clamp(GrayFormula, 0, 2) + 1) << 2;
			if (GammaMode == 0 && !ActiveHdr && pushconstants.GammaCorrection.x == 1.0f && pushconstants.GammaCorrection.y == 1.0f && pushconstants.GammaCorrection.z == 1.0f) presentShader |= 16;

			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			glDrawBuffer(GL_BACK);
			glReadBuffer(GL_BACK);
			glUseProgram(PresentPass.PresentProgram[presentShader]->Handle);

			GLViewport viewport = {};
			viewport.Width = (float)CurrentSizeX;
			viewport.Height = (float)CurrentSizeY;
			viewport.MaxDepth = 1.0f;
			SetViewport(viewport);

			glBindVertexArray(PresentPass.PPStepLayout->Handle);

			SetBufferData(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, PresentPass.PresentConstantBuffer.get(), &pushconstants, sizeof(GLPresentPushConstants));

			SetRasterizerState(PresentPass.RasterizerState.get());
			GLBuffer* cbs[1] = { PresentPass.PresentConstantBuffer.get() };
			SetUniformBuffers(0, 1, cbs);
			GLTexture2D* psResources[] = { PresentSource(), PresentPass.DitherTexture.get() };
			GLSampler* noSamplers[2] = { nullptr, nullptr }; // use the textures' own (linear) filtering, also when scaling up
			SetSamplers(0, 2, noSamplers);
			SetTextures(0, 2, psResources);
			SetDepthStencilState(PresentPass.DepthStencilState.get(), 0);
			SetBlendState(PresentPass.BlendState.get());
			glDrawArrays(GL_TRIANGLES, 0, 6);
		}

		if (UseVSync)
		{
			// Try use adaptive vsync if available
			if (!Viewport->SetGLSwapInterval(-1))
				Viewport->SetGLSwapInterval(1);
		}
		else
		{
			Viewport->SetGLSwapInterval(0);
		}

		auto swapStart = std::chrono::steady_clock::now();
		Viewport->SwapGLBuffers();
		glFrameCounters.swapMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - swapStart).count();

		Batch.Pipeline = nullptr;
		Batch.Tex = nullptr;
		Batch.Lightmap = nullptr;
		Batch.Detailtex = nullptr;
		Batch.Macrotex = nullptr;
		Batch.SceneIndexStart = 0;

		UpdateLODBias();
	}

	if (HitData)
	{
		// Resolve multisampling
		if (SceneBuffers.Multisample > 1)
		{
			glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.PPHitFramebuffer->Handle);
			glDrawBuffer(GL_COLOR_ATTACHMENT0);
			glReadBuffer(GL_COLOR_ATTACHMENT0);
			glUseProgram(PresentPass.HitResolveProgram->Handle);

			GLViewport viewport = {};
			viewport.X = (float)HitX;
			viewport.Y = (float)HitY;
			viewport.Width = (float)HitWidth;
			viewport.Height = (float)HitHeight;
			viewport.MaxDepth = 1.0f;
			SetViewport(viewport);

			glBindVertexArray(PresentPass.PPStepLayout->Handle);
			SetRasterizerState(PresentPass.RasterizerState.get());
			GLTexture2D* srvs[1] = { SceneBuffers.HitBuffer.get() };
			SetTextures(0, 1, srvs);
			SetDepthStencilState(PresentPass.DepthStencilState.get(), 0);
			SetBlendState(PresentPass.BlendState.get());

			glDrawArrays(GL_TRIANGLES, 0, 6);
		}
		else
		{
			glBindFramebuffer(GL_READ_FRAMEBUFFER, SceneBuffers.PPHitFramebuffer->Handle);
			glBindFramebuffer(GL_DRAW_FRAMEBUFFER, SceneBuffers.HitFramebuffer->Handle);
			glDrawBuffer(GL_COLOR_ATTACHMENT0);
			glReadBuffer(GL_COLOR_ATTACHMENT0);
			glBlitFramebuffer(HitX, HitY, HitX + HitWidth, HitY + HitHeight, HitX, HitY, HitX + HitWidth, HitY + HitHeight, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		}

#if 0
		// Copy the hit buffer to a mappable texture, but only the part we want to examine
		Context->CopySubresourceRegion(SceneBuffers.StagingHitBuffer, 0, 0, 0, 0, SceneBuffers.PPHitBuffer, 0, &box);

		// Lock the buffer and look for the last hit
		int hit = 0;
		GL_MAPPED_SUBRESOURCE mapping = {};
		HRESULT result = Context->Map(SceneBuffers.StagingHitBuffer, 0, GL_MAP_READ, 0, &mapping);
		if (SUCCEEDED(result))
		{
			int width = HitWidth;
			int height = HitHeight;
			for (int y = 0; y < height; y++)
			{
				const int* line = (const int*)(((const char*)mapping.pData) + y * mapping.RowPitch);
				for (int x = 0; x < width; x++)
				{
					hit = std::max(hit, line[x]);
				}
			}
			Context->Unmap(SceneBuffers.StagingHitBuffer, 0);
		}
		hit--;

		hit = std::max(hit, ForceHitIndex);

		if (hit >= 0 && hit < (int)HitQueries.size())
		{
			const HitQuery& query = HitQueries[hit];
			memcpy(HitData, HitBuffer.data() + query.Start, query.Count);
			*HitSize = query.Count;
		}
		else
		{
			*HitSize = 0;
		}
#endif
	}

	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDrawBuffer(GL_BACK);
	glReadBuffer(GL_BACK);

	HitQueryStack.clear();
	HitQueries.clear();
	HitBuffer.clear();
	HitData = nullptr;
	HitSize = nullptr;

	IsLocked = false;

	ThrowIfGLError("Unlock failed");
}

void GLRenderDevice::PushHit(const uint8_t* Data, int Count)
{
	if (Count <= 0) return;
	HitQueryStack.insert(HitQueryStack.end(), Data, Data + Count);

	SetHitLocation();
}

void GLRenderDevice::PopHit(int Count, bool bForce)
{
	if (bForce) // Force hit what we are popping
		ForceHitIndex = (int)(HitQueries.size() - 1);

	HitQueryStack.resize(HitQueryStack.size() - Count);

	SetHitLocation();
}

void GLRenderDevice::SetHitLocation()
{
	DrawBatches();

	if (!HitQueryStack.empty())
	{
		int index = (int)HitQueries.size();

		HitQuery query;
		query.Start = (int)HitBuffer.size();
		query.Count = (int)HitQueryStack.size();
		HitQueries.push_back(query);

		HitBuffer.insert(HitBuffer.end(), HitQueryStack.begin(), HitQueryStack.end());

		SceneConstants.HitIndex = index + 1;
	}
	else
	{
		SceneConstants.HitIndex = 0;
	}

	UploadSceneConstants();
}

void GLRenderDevice::DrawComplexSurface(SurfaceInfo& Surface, SurfaceFacet& Facet)
{
	uint32_t PolyFlags = ApplyPrecedenceRules(Surface.PolyFlags);

	ComplexSurfaceInfo info;
	info.facet = &Facet;
	info.tex = Textures->GetTexture(Surface.Texture, !!(PolyFlags & PF_Masked));

	// Diagnostic escape hatch: set SE_DEBUG_FORCE_FIRST_REAL_TEX=1 to reuse the FIRST real
	// (non-nulltex) world texture encountered for every subsequent world surface, instead of
	// each surface's own texture. Real textures sample as black no matter what (upload
	// correctness, mip completeness, a real shader interface bug, forced LOD 0, immutable
	// storage - all ruled out or fixed with no change), while nulltex - reused unchanged for
	// every world draw call - is proven to work. This isolates "real (non-1x1) textures are
	// broken" from "switching between many different bound textures across draw calls is
	// broken": a real texture reused with zero churn behaves like nulltex if it's the latter,
	// or still fails if it's the former.
	static const bool debugForceFirstRealTex = std::getenv("SE_DEBUG_FORCE_FIRST_REAL_TEX") != nullptr;
	static GLCachedTexture* debugFirstRealTex = nullptr;
	if (debugForceFirstRealTex)
	{
		if (!debugFirstRealTex && info.tex != nulltex)
			debugFirstRealTex = info.tex;
		if (debugFirstRealTex)
			info.tex = debugFirstRealTex;
	}

	// Diagnostic escape hatch: set SE_DEBUG_READBACK_WORLDTEX=1 to read real world surfaces'
	// base textures straight back from the GPU (via glGetTexImage) right after they're bound
	// here, and print stats + a few sample texels. This tells apart "the GPU-resident copy is
	// already black" (an upload-side driver bug) from "the copy is fine but sampling it at draw
	// time returns black" (a binding/sampler driver bug). Printed for the first several DISTINCT
	// real (non-nulltex), reasonably large (>=128px wide - skips tiny HUD/icon textures that may
	// be legitimately near-black by design) world textures encountered.
	static const bool debugReadbackWorldTex = std::getenv("SE_DEBUG_READBACK_WORLDTEX") != nullptr;
	static std::vector<GLuint> debugReadbackWorldTexSeen;
	if (debugReadbackWorldTex && debugReadbackWorldTexSeen.size() < 8 && info.tex != nulltex && info.tex->Texture)
	{
		GLuint handle = info.tex->Texture->Handle;
		bool alreadySeen = std::find(debugReadbackWorldTexSeen.begin(), debugReadbackWorldTexSeen.end(), handle) != debugReadbackWorldTexSeen.end();
		GLint w = 0, h = 0;
		glBindTexture(GL_TEXTURE_2D, handle);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
		if (!alreadySeen && w >= 128 && h >= 128)
		{
			debugReadbackWorldTexSeen.push_back(handle);
			std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
			glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
			GLenum err = glGetError();
			size_t center = ((pixels.size() / 2) / 4) * 4;
			int nonblack = 0;
			uint64_t sumR = 0, sumG = 0, sumB = 0;
			for (size_t i = 0; i < pixels.size(); i += 4)
			{
				if (pixels[i] || pixels[i + 1] || pixels[i + 2])
					nonblack++;
				sumR += pixels[i];
				sumG += pixels[i + 1];
				sumB += pixels[i + 2];
			}
			uint32_t texelCount = static_cast<uint32_t>(w) * h;
			fprintf(stderr, "[Readback] World base tex handle=%u %dx%d glGetTexImage err=0x%04x\n",
				handle, w, h, err);
			fprintf(stderr, "[Readback] %d/%u texels non-black. Avg=(%u,%u,%u) First=(%u,%u,%u,%u) Center=(%u,%u,%u,%u)\n",
				nonblack, texelCount,
				(unsigned)(sumR / texelCount), (unsigned)(sumG / texelCount), (unsigned)(sumB / texelCount),
				pixels[0], pixels[1], pixels[2], pixels[3],
				pixels[center], pixels[center + 1], pixels[center + 2], pixels[center + 3]);

			// Compute what the CPU-side source data (raw P8 indices run through the palette)
			// for this exact texture says the average should be, so it can be compared directly
			// against what actually landed on the GPU above - the decisive test for whether the
			// upload itself is losing/corrupting data on this driver.
			if (Surface.Texture && Surface.Texture->Format == TextureFormat::P8 && Surface.Texture->Palette
				&& Surface.Texture->NumMips > 0 && Surface.Texture->Mips && !Surface.Texture->Mips[0].Data.empty())
			{
				const UnrealMipmap& mip = Surface.Texture->Mips[0];
				const TextureColor* palette = Surface.Texture->Palette;
				uint64_t cpuSumR = 0, cpuSumG = 0, cpuSumB = 0;
				size_t texelN = (size_t)mip.Width * mip.Height;
				for (size_t i = 0; i < texelN && i < mip.Data.size(); i++)
				{
					const TextureColor& c = palette[mip.Data[i]];
					cpuSumR += c.R;
					cpuSumG += c.G;
					cpuSumB += c.B;
				}
				fprintf(stderr, "[Readback] CPU source (P8+palette) for same texture: %dx%d Avg=(%u,%u,%u)\n",
					mip.Width, mip.Height,
					(unsigned)(cpuSumR / texelN), (unsigned)(cpuSumG / texelN), (unsigned)(cpuSumB / texelN));
			}
		}
		glBindTexture(GL_TEXTURE_2D, 0);
	}

	// Diagnostic escape hatch: set SE_DEBUG_FORCE_NULLTEX_WORLD=1 to use the engine's own
	// known-good 1x1 white texture (used everywhere else as the "no texture" fallback) as the
	// base texture for world surfaces, through the completely normal render path (darkClamp,
	// color multiply, lightmap, everything - unlike SE_DEBUG_MAGENTA_WORLD/SHOW_BASETEX, which
	// bypass all of that). If world surfaces render white/lit instead of black, the texture
	// binding/sampling pipeline is fine and the real world textures' own uploaded data is bad;
	// if it's still black even with a texture that's known to work everywhere else, the bug is
	// in the binding/pipeline for this draw call, not any specific texture's content.
	static const bool debugForceNulltexWorld = std::getenv("SE_DEBUG_FORCE_NULLTEX_WORLD") != nullptr;
	if (debugForceNulltexWorld)
	{
		info.tex = nulltex;
	}
#ifdef __HAIKU__
	else
	{
		// Was a permanent workaround for world surfaces sampling as solid black on Haiku -
		// root-caused and fixed (see GLUploadManager::ShouldForceSingleMipLevel): any
		// mipmap-complete texture with more than one level sampled as black here, reproduced
		// identically on both Zink/NVK and Haiku's stock software Mesa, so every texture is now
		// forced to a single mip level on this platform, which restores real texture sampling.
		// Kept as a manual fallback (substitute nulltex + the real texture's average color) in
		// case some other case still needs it - set SE_FORCE_FLATCOLOR_WORKAROUND=1.
		static const bool forceWorkaround = std::getenv("SE_FORCE_FLATCOLOR_WORKAROUND") != nullptr;
		if (forceWorkaround)
		{
			info.texcolor = vec4(info.tex->AverageColorR, info.tex->AverageColorG, info.tex->AverageColorB, 1.0f);
			info.tex = nulltex;
		}
	}
#endif
	info.lightmap = Textures->GetTexture(Surface.LightMap, false, true);

	// Diagnostic escape hatch: set SE_DEBUG_READBACK_LIGHTMAP=1 to run the exact same GPU
	// readback as SE_DEBUG_READBACK_WORLDTEX, but on the lightmap texture instead of the base
	// texture. Base textures are proven correct on the GPU and are legitimately dim by design
	// (meant to be multiplied up by the lightmap), so if the lightmap itself reads back as
	// black, that alone would fully explain "dim base * black lightmap = pure black" without
	// the base texture being at fault at all - a texture we've never actually verified before.
	static const bool debugReadbackLightmap = std::getenv("SE_DEBUG_READBACK_LIGHTMAP") != nullptr;
	static std::vector<GLuint> debugReadbackLightmapSeen;
	if (debugReadbackLightmap && debugReadbackLightmapSeen.size() < 8 && info.lightmap != nulltex && info.lightmap->Texture)
	{
		GLuint handle = info.lightmap->Texture->Handle;
		bool alreadySeen = std::find(debugReadbackLightmapSeen.begin(), debugReadbackLightmapSeen.end(), handle) != debugReadbackLightmapSeen.end();
		GLint w = 0, h = 0;
		glBindTexture(GL_TEXTURE_2D, handle);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
		glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
		if (!alreadySeen && w > 0 && h > 0)
		{
			debugReadbackLightmapSeen.push_back(handle);
			std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
			glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
			GLenum err = glGetError();
			size_t center = ((pixels.size() / 2) / 4) * 4;
			int nonblack = 0;
			uint64_t sumR = 0, sumG = 0, sumB = 0;
			for (size_t i = 0; i < pixels.size(); i += 4)
			{
				if (pixels[i] || pixels[i + 1] || pixels[i + 2])
					nonblack++;
				sumR += pixels[i];
				sumG += pixels[i + 1];
				sumB += pixels[i + 2];
			}
			uint32_t texelCount = static_cast<uint32_t>(w) * h;
			fprintf(stderr, "[Readback] Lightmap handle=%u %dx%d glGetTexImage err=0x%04x\n",
				handle, w, h, err);
			fprintf(stderr, "[Readback] %d/%u texels non-black. Avg=(%u,%u,%u) First=(%u,%u,%u,%u) Center=(%u,%u,%u,%u)\n",
				nonblack, texelCount,
				(unsigned)(sumR / texelCount), (unsigned)(sumG / texelCount), (unsigned)(sumB / texelCount),
				pixels[0], pixels[1], pixels[2], pixels[3],
				pixels[center], pixels[center + 1], pixels[center + 2], pixels[center + 3]);
		}
		glBindTexture(GL_TEXTURE_2D, 0);
	}

	info.macrotex = Textures->GetTexture(Surface.MacroTexture, false);
	info.detailtex = Textures->GetTexture(Surface.DetailTexture, false, true);
	// Fogmaps stay half floats on the PowerVR, where lightmaps are RGBA8: there (Mesa's Zink over pvr) some small
	// RGBA8 fogmaps (5x5, 6x6, 6x30 in the UT city intro) whose alpha is not 255 read back and sample as garbage
	// right after the upload, even after a glFinish: rainbow patches on the walls. Half floats come back intact.
	info.fogmap = (Surface.FogMap && Surface.FogMap->NumMips > 0 && !Surface.FogMap->Mips[0].Data.empty()) ?
		Textures->GetTexture(Surface.FogMap, false, true, true) : nulltex;
	info.editorcolor = nullptr;

	if (Surface.DetailTexture && Surface.FogMap) info.detailtex = nulltex;

	if (info.fogmap != nulltex)
		info.detailtex = info.fogmap;

	SetPipeline(PolyFlags, false);
	SetDescriptorSet(PolyFlags, info);

	DrawComplexSurfaceFaces(info);

	Stats.ComplexSurfaces++;
}

void GLRenderDevice::DrawComplexSurfaceFaces(const ComplexSurfaceInfo& info)
{
	if (info.facet->VertexCount < 3)
		return;

	// Diagnostic escape hatch: set SE_DISABLE_LIGHTMAP=1 to skip the lightmap multiply
	// on world geometry entirely, to help tell apart "the lightmap texture/sample is
	// bad on this driver" from "something else about this draw call is wrong".
	static const bool disableLightmap = std::getenv("SE_DISABLE_LIGHTMAP") != nullptr;

	// Diagnostic escape hatch: set SE_DEBUG_MAGENTA_WORLD=1 to paint every world surface
	// flat magenta instead of sampling any texture/lightmap. If the world stays black with
	// this set, the surfaces aren't even being rasterized (a geometry/state problem); if it
	// turns magenta, rasterization is fine and the problem is specifically in what gets
	// sampled/computed for the pixel color.
	static const bool debugMagenta = std::getenv("SE_DEBUG_MAGENTA_WORLD") != nullptr;

	// Diagnostic escape hatch: set SE_DEBUG_SHOW_BASETEX=1 to show exactly what the base
	// "tex" sampler returns per-pixel, bypassing darkClamp/color-multiply/lightmap/everything
	// else. Confirmed the world is being rasterized (SE_DEBUG_MAGENTA_WORLD) and that
	// disabling just the lightmap (SE_DISABLE_LIGHTMAP) doesn't help - this narrows down
	// whether the base texture sample itself is the black culprit.
	static const bool debugShowBaseTex = std::getenv("SE_DEBUG_SHOW_BASETEX") != nullptr;

	// Diagnostic escape hatch: set SE_DEBUG_FORCE_LOD0=1 to bypass the driver's automatically
	// computed (screen-space-derivative-based) LOD for the base texture and always sample mip
	// level 0. World surfaces are large, often screen-filling polygons with much steeper
	// per-pixel texture-coordinate derivatives than a typical mesh - if automatic LOD selection
	// is landing on an inappropriately high (small) mip level for them, this isolates that.
	static const bool debugForceLod0 = std::getenv("SE_DEBUG_FORCE_LOD0") != nullptr;

	// Diagnostic escape hatch: set SE_DEBUG_WRAP_TEXCOORD=1 to pre-wrap the base texture's s/t
	// coordinates into [0,1) on the CPU before upload, instead of relying on the GPU's GL_REPEAT
	// wrapping. World surface UVs are computed here from world-space positions (u - UPan) * UMult,
	// which for a normal-sized level can land far outside [0,1] (tens to hundreds) - the sampler
	// is expected to fold that back down via GL_REPEAT. Mesh (Gouraud) UVs are already close to
	// [0,1] by contrast. SE_DEBUG_FORCE_LOD0 already ruled out automatic derivative-based LOD
	// selection as the culprit, but textureLod() still goes through the same GPU-side wrap logic -
	// this isolates whether wrapping a large out-of-range REPEAT coordinate is itself broken on
	// this Zink/NVK driver, independent of which LOD gets sampled. Wrapping per-vertex like this
	// will visibly tear the texture across the polygon (expected/harmless for this test) - the
	// only thing that matters is whether real texture detail appears at all instead of solid black.
	static const bool debugWrapTexCoord = std::getenv("SE_DEBUG_WRAP_TEXCOORD") != nullptr;

	uint32_t flags = 0;
	if (debugMagenta) flags |= 128;
	if (debugShowBaseTex) flags |= 256;
	if (debugForceLod0) flags |= 512;
	if (info.lightmap != nulltex && !disableLightmap) flags |= 1;
	if (info.macrotex != nulltex) flags |= 2;
	if (info.detailtex != nulltex && info.fogmap == nulltex) flags |= 4;
	if (info.fogmap != nulltex) flags |= 8;
	if (LightMode == 1) flags |= 64;
	if (!info.tex->DarkClamped) flags |= 1024; // see GLUploadManager CanDarkClamp
	if (info.macrotex != nulltex && !info.macrotex->DarkClamped) flags |= 2048;

	vec3 xaxis = info.facet->MapCoords.XAxis;
	vec3 yaxis = info.facet->MapCoords.YAxis;
	float UDot = dot(xaxis, info.facet->MapCoords.Origin);
	float VDot = dot(yaxis, info.facet->MapCoords.Origin);

	float UPan = UDot + info.tex->PanX;
	float VPan = VDot + info.tex->PanY;
	float LMUPan = UDot + info.lightmap->PanX - 0.5f * info.lightmap->UScale;
	float LMVPan = VDot + info.lightmap->PanY - 0.5f * info.lightmap->VScale;
	float MacroUPan = UDot + info.macrotex->PanX;
	float MacroVPan = VDot + info.macrotex->PanY;
	float DetailUPan = UDot + (info.fogmap == nulltex ? info.detailtex->PanX : info.fogmap->PanX - 0.5f * info.fogmap->UScale);
	float DetailVPan = VDot + (info.fogmap == nulltex ? info.detailtex->PanY : info.fogmap->PanY - 0.5f * info.fogmap->VScale);

	float UMult = info.tex->UMult;
	float VMult = info.tex->VMult;
	float LMUMult = info.lightmap->UMult;
	float LMVMult = info.lightmap->VMult;
	float MacroUMult = info.macrotex->UMult;
	float MacroVMult = info.macrotex->VMult;
	float DetailUMult = info.fogmap == nulltex ? info.detailtex->UMult : info.fogmap->UMult;
	float DetailVMult = info.fogmap == nulltex ? info.detailtex->VMult : info.fogmap->VMult;

	// Diagnostic escape hatch: set SE_DEBUG_PRINT_TEXCOORD=1 to print the base texture's Pan/Mult
	// values and the first vertex's raw computed s/t for the first several world surfaces to
	// stderr, flagging NaN/Infinity explicitly. SE_DEBUG_SHOW_BASETEX has now been proven black
	// on two completely unrelated renderer backends (Zink/NVK hardware and llvmpipe software),
	// ruling out any GPU driver as the cause - the bug has to be in our own computed data.
	// SE_DEBUG_WRAP_TEXCOORD's floor()-based wrap didn't help either, which is consistent with
	// (not just coincidence): floor(NaN)=NaN and floor(Inf)=Inf, so a NaN/Infinity texcoord would
	// survive that "wrap" unchanged - if UMult/VMult end up Inf/NaN (e.g. from a zero UScale or
	// USize feeding UMult = 1.0f/(uscale*USize)), sampling with a NaN/Inf coordinate is undefined
	// behavior and reads back as black on most implementations. This test looks at the actual
	// numbers directly instead of inferring from another visual result.
	static const bool debugPrintTexCoord = std::getenv("SE_DEBUG_PRINT_TEXCOORD") != nullptr;
	static int debugPrintTexCoordCount = 0;
	if (debugPrintTexCoord && debugPrintTexCoordCount < 20)
	{
		debugPrintTexCoordCount++;
		bool bad = !std::isfinite(UMult) || !std::isfinite(VMult) || !std::isfinite(UPan) || !std::isfinite(VPan);
		fprintf(stderr, "[TexCoord] UPan=%f VPan=%f UMult=%f VMult=%f UScale=%f VScale=%f%s\n",
			UPan, VPan, UMult, VMult, info.tex->UScale, info.tex->VScale,
			bad ? "  <-- NON-FINITE" : "");
		if (info.facet->VertexCount > 0)
		{
			vec3 p0 = info.facet->Vertices[0];
			float u0 = dot(xaxis, p0);
			float v0 = dot(yaxis, p0);
			float s0 = (u0 - UPan) * UMult;
			float t0 = (v0 - VPan) * VMult;
			fprintf(stderr, "[TexCoord]   vertex0 u=%f v=%f -> s=%f t=%f%s\n",
				u0, v0, s0, t0, (!std::isfinite(s0) || !std::isfinite(t0)) ? "  <-- NON-FINITE" : "");
		}
	}

	vec4 color = info.editorcolor ? *info.editorcolor : vec4(1.0f);
	color *= info.texcolor;

	// The lightmap's 2x (no OneXBlending) goes into the vertex color instead of a multiply per pixel
	if ((flags & 1) && !(flags & 64))
	{
		color.r *= 2.0f;
		color.g *= 2.0f;
		color.b *= 2.0f;
		flags |= 4096;
	}

	auto pts = info.facet->Vertices;
	uint32_t vcount = info.facet->VertexCount;

	uint32_t icount = (vcount - 2) * 3;
	auto alloc = ReserveVertices(vcount, icount);
	if (alloc.vptr)
	{
		GLSceneVertex* vptr = alloc.vptr;
		uint32_t* iptr = alloc.iptr;
		uint32_t vpos = alloc.vpos;

		for (uint32_t i = 0; i < vcount; i++)
		{
			vec3 point = pts[i];
			float u = dot(xaxis, point);
			float v = dot(yaxis, point);

			vptr->Flags = flags;
			vptr->Position.x = point.x;
			vptr->Position.y = point.y;
			vptr->Position.z = point.z;
			float texS = (u - UPan) * UMult;
			float texT = (v - VPan) * VMult;
			if (debugWrapTexCoord)
			{
				texS -= std::floor(texS);
				texT -= std::floor(texT);
			}
			vptr->TexCoord.s = texS;
			vptr->TexCoord.t = texT;
			vptr->TexCoord2.s = (u - LMUPan) * LMUMult;
			vptr->TexCoord2.t = (v - LMVPan) * LMVMult;
			vptr->TexCoord3.s = (u - MacroUPan) * MacroUMult;
			vptr->TexCoord3.t = (v - MacroVPan) * MacroVMult;
			vptr->TexCoord4.s = (u - DetailUPan) * DetailUMult;
			vptr->TexCoord4.t = (v - DetailVPan) * DetailVMult;
			vptr->Color = color;
			vptr++;
		}

		for (uint32_t i = vpos + 2; i < vpos + vcount; i++)
		{
			*(iptr++) = vpos;
			*(iptr++) = i - 1;
			*(iptr++) = i;
		}

		UseVertices(vcount, icount, flags);
	}
}

void GLRenderDevice::DrawStencilPolygon(StencilPolygonType type, const vec3* Pts, int NumPts)
{
	if (NumPts < 3) return;

	SetPipeline(&ScenePass.StencilPipelines[(int)type]);
	SetDescriptorSet(0);

	auto alloc = ReserveVertices(NumPts, (NumPts - 2) * 3);
	if (alloc.vptr)
	{
		GLSceneVertex* vptr = alloc.vptr;
		uint32_t* iptr = alloc.iptr;
		uint32_t vpos = alloc.vpos;

		GLSceneVertex* vertex = vptr;
		for (int i = 0; i < NumPts; i++)
		{
			const vec3* P = Pts + i;
			vertex->Flags = 0;
			vertex->Position.x = P->x;
			vertex->Position.y = P->y;
			vertex->Position.z = P->z;
			vertex->TexCoord.s = 0.0f;
			vertex->TexCoord.t = 0.0f;
			vertex->TexCoord2.s = 0.0f;
			vertex->TexCoord2.t = 0.0f;
			vertex->TexCoord3.s = 0.0f;
			vertex->TexCoord3.t = 0.0f;
			vertex->TexCoord4.s = 0.0f;
			vertex->TexCoord4.t = 0.0f;
			vertex->Color.r = 1.0f;
			vertex->Color.g = 1.0f;
			vertex->Color.b = 1.0f;
			vertex->Color.a = 1.0f;
			vertex++;
		}

		uint32_t vstart = vpos;
		uint32_t vcount = NumPts;
		for (uint32_t i = vstart + 2; i < vstart + vcount; i++)
		{
			*(iptr++) = vstart;
			*(iptr++) = i - 1;
			*(iptr++) = i;
		}

		UseVertices(NumPts, (NumPts - 2) * 3, 0);
	}

	Stats.StencilPolygons++;
}

void GLRenderDevice::DrawGouraudPolygon(TextureInfo& Info, const GouraudVertex* Pts, int NumPts, uint32_t PolyFlags)
{
	if (NumPts < 3) return;

	PolyFlags = ApplyPrecedenceRules(PolyFlags);

	GLCachedTexture* tex = Textures->GetTexture(&Info, !!(PolyFlags & PF_Masked));

	SetPipeline(PolyFlags, false);
	SetDescriptorSet(PolyFlags, tex);

	float UMult = tex->UMult;
	float VMult = tex->VMult;

	int flags = (PolyFlags & (PF_RenderFog | PF_Translucent | PF_Modulated)) == PF_RenderFog ? 16 : 0;
	if ((PolyFlags & (PF_Translucent | PF_Modulated)) == 0 && LightMode == 2) flags |= 32;
	if (!tex->DarkClamped) flags |= 1024;

	auto alloc = ReserveVertices(NumPts, (NumPts - 2) * 3);
	if (alloc.vptr)
	{
		GLSceneVertex* vptr = alloc.vptr;
		uint32_t* iptr = alloc.iptr;
		uint32_t vpos = alloc.vpos;

		if (PolyFlags & PF_Modulated)
		{
			GLSceneVertex* vertex = vptr;

			for (int i = 0; i < NumPts; i++)
			{
				const GouraudVertex* P = Pts + i;
				vertex->Flags = flags;
				vertex->Position.x = P->Point.x;
				vertex->Position.y = P->Point.y;
				vertex->Position.z = P->Point.z;
				vertex->TexCoord.s = P->UV.x * UMult;
				vertex->TexCoord.t = P->UV.y * VMult;
				vertex->TexCoord2.s = P->Fog.x;
				vertex->TexCoord2.t = P->Fog.y;
				vertex->TexCoord3.s = P->Fog.z;
				vertex->TexCoord3.t = P->Fog.w;
				vertex->TexCoord4.s = 0.0f;
				vertex->TexCoord4.t = 0.0f;
				vertex->Color.r = 1.0f;
				vertex->Color.g = 1.0f;
				vertex->Color.b = 1.0f;
				vertex->Color.a = 1.0f;
				vertex++;
			}
		}
		else
		{
			GLSceneVertex* vertex = vptr;
			for (int i = 0; i < NumPts; i++)
			{
				const GouraudVertex* P = Pts + i;
				vertex->Flags = flags;
				vertex->Position.x = P->Point.x;
				vertex->Position.y = P->Point.y;
				vertex->Position.z = P->Point.z;
				vertex->TexCoord.s = P->UV.x * UMult;
				vertex->TexCoord.t = P->UV.y * VMult;
				vertex->TexCoord2.s = P->Fog.x;
				vertex->TexCoord2.t = P->Fog.y;
				vertex->TexCoord3.s = P->Fog.z;
				vertex->TexCoord3.t = P->Fog.w;
				vertex->TexCoord4.s = 0.0f;
				vertex->TexCoord4.t = 0.0f;
				vertex->Color.r = P->Light.x;
				vertex->Color.g = P->Light.y;
				vertex->Color.b = P->Light.z;
				vertex->Color.a = 1.0f;
				vertex++;
			}
		}

		uint32_t vstart = vpos;
		uint32_t vcount = NumPts;
		for (uint32_t i = vstart + 2; i < vstart + vcount; i++)
		{
			*(iptr++) = vstart;
			*(iptr++) = i - 1;
			*(iptr++) = i;
		}

		UseVertices(NumPts, (NumPts - 2) * 3, flags);
	}

	Stats.GouraudPolygons++;
}

void GLRenderDevice::DrawTile(TextureInfo& Info, float X, float Y, float XL, float YL, float U, float V, float UL, float VL, float Z, vec4 Color, vec4 Fog, uint32_t PolyFlags)
{
	PolyFlags = ApplyPrecedenceRules(PolyFlags);

	if (PolyFlags == PF_SubpixelFont)
	{
		AddDrawBatch();
		Batch.BlendConstants[0] = Color.x;
		Batch.BlendConstants[1] = Color.y;
		Batch.BlendConstants[2] = Color.z;
		Batch.BlendConstants[3] = Color.w;
		Color = vec4(1.0f);
	}

	GLCachedTexture* tex = Textures->GetTexture(&Info, !!(PolyFlags & PF_Masked));
	uint32_t tileFlags = tex->DarkClamped ? 0 : 1024;
	float UMult = tex->UMult;
	float VMult = tex->VMult;
	float u0 = U * UMult;
	float v0 = V * VMult;
	float u1 = (U + UL) * UMult;
	float v1 = (V + VL) * VMult;
	bool clamp = (u0 >= 0.0f && u1 <= 1.00001f && v0 >= 0.0f && v1 <= 1.00001f);

	SetPipeline(PolyFlags, true);
	SetDescriptorSet(PolyFlags, tex, clamp);

	if (SceneBuffers.Multisample > 1)
	{
		XL = std::floor(X + XL + 0.5f);
		YL = std::floor(Y + YL + 0.5f);
		X = std::floor(X + 0.5f);
		Y = std::floor(Y + 0.5f);
		XL = XL - X;
		YL = YL - Y;
	}

	auto alloc = ReserveVertices(4, 6);
	if (alloc.vptr)
	{
		GLSceneVertex* vptr = alloc.vptr;
		uint32_t* iptr = alloc.iptr;
		uint32_t vpos = alloc.vpos;

		float r, g, b, a;
		if (PolyFlags & PF_Modulated)
		{
			r = 1.0f;
			g = 1.0f;
			b = 1.0f;
		}
		else
		{
			r = Color.x;
			g = Color.y;
			b = Color.z;
		}
		a = 1.0f;

		float rfx2z = RFX2 * Z;
		float rfy2z = RFY2 * Z;
		X -= CurrentFrame->FX2;
		Y -= CurrentFrame->FY2;
		XL += X;
		YL += Y;
		U *= UMult;
		UL = U + UL * UMult;
		V *= VMult;
		VL = V + VL * VMult;

		vptr[0].Flags = tileFlags;
		vptr[0].Position.x = rfx2z * X;
		vptr[0].Position.y = rfy2z * Y;
		vptr[0].Position.z = Z;
		vptr[0].TexCoord.s = U;
		vptr[0].TexCoord.t = V;
		vptr[0].TexCoord2.s = 0.0f;
		vptr[0].TexCoord2.t = 0.0f;
		vptr[0].TexCoord3.s = 0.0f;
		vptr[0].TexCoord3.t = 0.0f;
		vptr[0].TexCoord4.s = 0.0f;
		vptr[0].TexCoord4.t = 0.0f;
		vptr[0].Color.r = r;
		vptr[0].Color.g = g;
		vptr[0].Color.b = b;
		vptr[0].Color.a = a;

		vptr[1].Flags = tileFlags;
		vptr[1].Position.x = rfx2z * XL;
		vptr[1].Position.y = rfy2z * Y;
		vptr[1].Position.z = Z;
		vptr[1].TexCoord.s = UL;
		vptr[1].TexCoord.t = V;
		vptr[1].TexCoord2.s = 0.0f;
		vptr[1].TexCoord2.t = 0.0f;
		vptr[1].TexCoord3.s = 0.0f;
		vptr[1].TexCoord3.t = 0.0f;
		vptr[1].TexCoord4.s = 0.0f;
		vptr[1].TexCoord4.t = 0.0f;
		vptr[1].Color.r = r;
		vptr[1].Color.g = g;
		vptr[1].Color.b = b;
		vptr[1].Color.a = a;

		vptr[2].Flags = tileFlags;
		vptr[2].Position.x = rfx2z * XL;
		vptr[2].Position.y = rfy2z * YL;
		vptr[2].Position.z = Z;
		vptr[2].TexCoord.s = UL;
		vptr[2].TexCoord.t = VL;
		vptr[2].TexCoord2.s = 0.0f;
		vptr[2].TexCoord2.t = 0.0f;
		vptr[2].TexCoord3.s = 0.0f;
		vptr[2].TexCoord3.t = 0.0f;
		vptr[2].TexCoord4.s = 0.0f;
		vptr[2].TexCoord4.t = 0.0f;
		vptr[2].Color.r = r;
		vptr[2].Color.g = g;
		vptr[2].Color.b = b;
		vptr[2].Color.a = a;

		vptr[3].Flags = tileFlags;
		vptr[3].Position.x = rfx2z * X;
		vptr[3].Position.y = rfy2z * YL;
		vptr[3].Position.z = Z;
		vptr[3].TexCoord.s = U;
		vptr[3].TexCoord.t = VL;
		vptr[3].TexCoord2.s = 0.0f;
		vptr[3].TexCoord2.t = 0.0f;
		vptr[3].TexCoord3.s = 0.0f;
		vptr[3].TexCoord3.t = 0.0f;
		vptr[3].TexCoord4.s = 0.0f;
		vptr[3].TexCoord4.t = 0.0f;
		vptr[3].Color.r = r;
		vptr[3].Color.g = g;
		vptr[3].Color.b = b;
		vptr[3].Color.a = a;

		iptr[0] = vpos;
		iptr[1] = vpos + 1;
		iptr[2] = vpos + 2;
		iptr[3] = vpos;
		iptr[4] = vpos + 2;
		iptr[5] = vpos + 3;

		UseVertices(4, 6, 0);
	}

	Stats.Tiles++;
}

vec4 GLRenderDevice::ApplyInverseGamma(vec4 color)
{
	if (IsOrtho)
		return color;
	float brightness = clamp(Brightness * 2.0f, 0.05f, 2.99f);
	float gammaRed = std::max(brightness + GammaOffset + GammaOffsetRed, 0.001f);
	float gammaGreen = std::max(brightness + GammaOffset + GammaOffsetGreen, 0.001f);
	float gammaBlue = std::max(brightness + GammaOffset + GammaOffsetBlue, 0.001f);
	return vec4(pow(color.r, gammaRed), pow(color.g, gammaGreen), pow(color.b, gammaBlue), color.a);
}

void GLRenderDevice::Draw3DLine(vec4 Color, uint32_t LineFlags, vec3 P1, vec3 P2)
{
	if (IsOrtho)
	{
		auto Frame = CurrentFrame;
		P1.x = (P1.x) / Frame->Zoom + Frame->FX2;
		P1.y = (P1.y) / Frame->Zoom + Frame->FY2;
		P1.z = 1;
		P2.x = (P2.x) / Frame->Zoom + Frame->FX2;
		P2.y = (P2.y) / Frame->Zoom + Frame->FY2;
		P2.z = 1;

		if (std::abs(P2.x - P1.x) + std::abs(P2.y - P1.y) >= 0.2)
		{
			Draw2DLine(Color, LineFlags, P1, P2);
		}
		else if (IsOrthoLowDetail)
		{
			Draw2DPoint(Color, LINE_None, P1.x - 1, P1.y - 1, P1.x + 1, P1.y + 1, P1.z);
		}
	}
	else
	{
		bool occlude = !!(LineFlags & LINE_DepthCued);
		SetPipeline(&ScenePass.LinePipeline[occlude]);
		SetDescriptorSet(PF_Highlighted);
		vec4 color = ApplyInverseGamma(vec4(Color.x, Color.y, Color.z, 1.0f));

		auto alloc = ReserveVertices(2, 2);
		if (alloc.vptr)
		{
			GLSceneVertex* vptr = alloc.vptr;
			uint32_t* iptr = alloc.iptr;
			uint32_t vpos = alloc.vpos;

			vptr[0] = { 0, vec3(P1.x, P1.y, P1.z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };
			vptr[1] = { 0, vec3(P2.x, P2.y, P2.z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };

			iptr[0] = vpos;
			iptr[1] = vpos + 1;

			UseVertices(2, 2, 0);
		}
	}
}

void GLRenderDevice::Draw2DLine(vec4 Color, uint32_t LineFlags, vec3 P1, vec3 P2)
{
	bool occlude = !!(LineFlags & LINE_DepthCued);
	SetPipeline(&ScenePass.LinePipeline[occlude]);
	SetDescriptorSet(PF_Highlighted);
	vec4 color = ApplyInverseGamma(vec4(Color.x, Color.y, Color.z, 1.0f));

	auto alloc = ReserveVertices(2, 2);
	if (alloc.vptr)
	{
		GLSceneVertex* vptr = alloc.vptr;
		uint32_t* iptr = alloc.iptr;
		uint32_t vpos = alloc.vpos;

		auto Frame = CurrentFrame;
		vptr[0] = { 0, vec3(RFX2 * P1.z * (P1.x - Frame->FX2), RFY2 * P1.z * (P1.y - Frame->FY2), P1.z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };
		vptr[1] = { 0, vec3(RFX2 * P2.z * (P2.x - Frame->FX2), RFY2 * P2.z * (P2.y - Frame->FY2), P2.z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };

		iptr[0] = vpos;
		iptr[1] = vpos + 1;

		UseVertices(2, 2, 0);
	}
}

void GLRenderDevice::Draw2DPoint(vec4 Color, uint32_t LineFlags, float X1, float Y1, float X2, float Y2, float Z)
{
	bool occlude = !!(LineFlags & LINE_DepthCued);
	SetPipeline(&ScenePass.PointPipeline[occlude]);
	SetDescriptorSet(PF_Highlighted);
	vec4 color = ApplyInverseGamma(vec4(Color.x, Color.y, Color.z, 1.0f));

	auto alloc = ReserveVertices(4, 6);
	if (alloc.vptr)
	{
		GLSceneVertex* vptr = alloc.vptr;
		uint32_t* iptr = alloc.iptr;
		uint32_t vpos = alloc.vpos;

		auto Frame = CurrentFrame;
		vptr[0] = { 0, vec3(RFX2 * Z * (X1 - Frame->FX2 - 0.5f), RFY2 * Z * (Y1 - Frame->FY2 - 0.5f), Z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };
		vptr[1] = { 0, vec3(RFX2 * Z * (X2 - Frame->FX2 + 0.5f), RFY2 * Z * (Y1 - Frame->FY2 - 0.5f), Z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };
		vptr[2] = { 0, vec3(RFX2 * Z * (X2 - Frame->FX2 + 0.5f), RFY2 * Z * (Y2 - Frame->FY2 + 0.5f), Z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };
		vptr[3] = { 0, vec3(RFX2 * Z * (X1 - Frame->FX2 - 0.5f), RFY2 * Z * (Y2 - Frame->FY2 + 0.5f), Z), vec2(0.0f), vec2(0.0f), vec2(0.0f), vec2(0.0f), color };

		iptr[0] = vpos;
		iptr[1] = vpos + 1;
		iptr[2] = vpos + 2;
		iptr[3] = vpos;
		iptr[4] = vpos + 2;
		iptr[5] = vpos + 3;

		UseVertices(4, 6, 0);
	}
}

void GLRenderDevice::SetStencilRef(int reference)
{
	if (StencilRef != reference)
	{
		DrawBatches();
		StencilRef = reference;
	}
}

void GLRenderDevice::ClearZ()
{
	DrawBatches();

	glDepthMask(GL_TRUE);
	glClearDepth(1.0f);
	glClear(GL_DEPTH_BUFFER_BIT);
}

void GLRenderDevice::ReadPixels(TextureColor* Pixels)
{
	UnmapVertices();

#if 0
	GLTexture2D* stagingTexture = nullptr;

	GL_TEXTURE2D_DESC texDesc = {};
	texDesc.Usage = GL_USAGE_STAGING;
	texDesc.BindFlags = 0;
	texDesc.Width = SceneBuffers.Width;
	texDesc.Height = SceneBuffers.Height;
	texDesc.MipLevels = 1;
	texDesc.ArraySize = 1;
	texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	texDesc.SampleDesc.Count = 1;
	texDesc.SampleDesc.Quality = 0;
	texDesc.CPUAccessFlags = GL_CPU_ACCESS_READ;
	HRESULT result = Device->CreateTexture2D(&texDesc, nullptr, &stagingTexture);
	if (FAILED(result))
		return;
	SetDebugName(stagingTexture, "ReadPixels.StagingTexture");
#endif
	if (GammaCorrectScreenshots)
	{
		GLPresentPushConstants pushconstants = GetGLPresentPushConstants();

		// Select present shader based on what the user is actually using
		int presentShader = 0;
		if (ActiveHdr) presentShader |= 1;
		if (GammaMode == 1) presentShader |= 2;
		if (pushconstants.Brightness != 0.0f || pushconstants.Contrast != 1.0f || pushconstants.Saturation != 1.0f) presentShader |= (clamp(GrayFormula, 0, 2) + 1) << 2;
		if (GammaMode == 0 && !ActiveHdr && pushconstants.GammaCorrection.x == 1.0f && pushconstants.GammaCorrection.y == 1.0f && pushconstants.GammaCorrection.z == 1.0f) presentShader |= 16;

		glBindFramebuffer(GL_FRAMEBUFFER, SceneBuffers.PPFramebuffer[1]->Handle);
		glDrawBuffer(GL_COLOR_ATTACHMENT0);
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		glUseProgram(PresentPass.PresentProgram[presentShader]->Handle);

		GLViewport viewport = {};
		viewport.Width = (float)CurrentSizeX;
		viewport.Height = (float)CurrentSizeY;
		viewport.MaxDepth = 1.0f;
		SetViewport(viewport);

		glBindVertexArray(PresentPass.PPStepLayout->Handle);

		SetBufferData(GL_UNIFORM_BUFFER, GL_STREAM_DRAW, PresentPass.PresentConstantBuffer.get(), &pushconstants, sizeof(GLPresentPushConstants));

		GLBuffer* cbs[1] = { PresentPass.PresentConstantBuffer.get() };
		GLTexture2D* psResources[] = { PresentSource(), PresentPass.DitherTexture.get() };
		SetRasterizerState(PresentPass.RasterizerState.get());
		SetUniformBuffers(0, 1, cbs);
		SetTextures(0, 2, psResources);
		SetDepthStencilState(PresentPass.DepthStencilState.get(), 0);
		SetBlendState(PresentPass.BlendState.get());
		glDrawArrays(GL_TRIANGLES, 0, 6);

#if 0
		Context->CopyResource(stagingTexture, SceneBuffers.PPImage[1]);
#endif
	}
	else
	{
#if 0
		Context->CopyResource(stagingTexture, SceneBuffers.PPImage[0]);
#endif
	}

#if 0
	GL_MAPPED_SUBRESOURCE mapped = {};
	result = Context->Map(stagingTexture, 0, GL_MAP_READ, 0, &mapped);
	if (SUCCEEDED(result))
	{
		uint8_t* srcpixels = (uint8_t*)mapped.pData;
		int w = CurrentSizeX;
		int h = CurrentSizeY;
		void* data = Pixels;

		for (int y = 0; y < h; y++)
		{
			int desty = GammaCorrectScreenshots ? y : (h - y - 1);
			uint8_t* dest = (uint8_t*)data + desty * w * 4;
			uint16_t* src = (uint16_t*)(srcpixels + y * mapped.RowPitch);
			for (int x = 0; x < w; x++)
			{
				float red = halfToFloatSimple(*(src++));
				float green = halfToFloatSimple(*(src++));
				float blue = halfToFloatSimple(*(src++));
				float alpha = halfToFloatSimple(*(src++));

				dest[0] = (int)clamp(std::round(blue * 255.0f), 0.0f, 255.0f);
				dest[1] = (int)clamp(std::round(green * 255.0f), 0.0f, 255.0f);
				dest[2] = (int)clamp(std::round(red * 255.0f), 0.0f, 255.0f);
				dest[3] = (int)clamp(std::round(alpha * 255.0f), 0.0f, 255.0f);
				dest += 4;
			}
		}

		Context->Unmap(stagingTexture, 0);
	}

	stagingTexture->Release();
#endif

	if (IsLocked)
		MapVertices(false);
}

void GLRenderDevice::EndFlash()
{
	vec4 color(FlashFog.x, FlashFog.y, FlashFog.z, 1.0f - std::min(FlashScale.x * 2.0f, 1.0f));

	// The flash is blended as color + dest * (1 - alpha). With no fog colour and zero alpha it changes
	// nothing, yet a fullscreen quad costs a whole extra layer of shading (as much as the visible world
	// on a tile-based GPU like the PowerVR). UT sets FlashScale 1 / FlashFog 0 every frame, so skip it then.
	const float noEffect = 0.5f / 255.0f;
	bool hasEffect = color.x > noEffect || color.y > noEffect || color.z > noEffect || color.w > noEffect;

	if (hasEffect && (FlashScale != vec4(0.5f, 0.5f, 0.5f, 0.0f) || FlashFog != vec4(0.0f, 0.0f, 0.0f, 0.0f)))
	{
		DrawBatches();
		vec2 zero2(0.0f);

		SceneConstants.ObjectToProjection = mat4::identity();
		SceneConstants.ObjectToView = mat4::identity();
		SceneConstants.NearClip = vec4(0.0f, 0.0f, 0.0f, 0.0f);
		SceneConstants.PortalClip = vec4(0.0f, 0.0f, 0.0f, 0.0f);

		UploadSceneConstants();

		SetPipeline(PF_Highlighted, true);
		SetDescriptorSet(0);

		auto alloc = ReserveVertices(4, 6);
		if (alloc.vptr)
		{
			GLSceneVertex* vptr = alloc.vptr;
			uint32_t* iptr = alloc.iptr;
			uint32_t vpos = alloc.vpos;

			vptr[0] = { 0, vec3(-1.0f, -1.0f, 0.0f), zero2, zero2, zero2, zero2, color };
			vptr[1] = { 0, vec3(1.0f, -1.0f, 0.0f), zero2, zero2, zero2, zero2, color };
			vptr[2] = { 0, vec3(1.0f,  1.0f, 0.0f), zero2, zero2, zero2, zero2, color };
			vptr[3] = { 0, vec3(-1.0f,  1.0f, 0.0f), zero2, zero2, zero2, zero2, color };

			iptr[0] = vpos;
			iptr[1] = vpos + 1;
			iptr[2] = vpos + 2;
			iptr[3] = vpos;
			iptr[4] = vpos + 2;
			iptr[5] = vpos + 3;

			UseVertices(4, 6, 0);
		}

		DrawBatches();
		if (CurrentFrame)
			SetSceneNode(CurrentFrame);
	}
}

void GLRenderDevice::SetSceneNode(SceneNode* Frame)
{
	DrawBatches();

	CurrentFrame = Frame;
	Aspect = Frame->FY / Frame->FX;
	RProjZ = (float)std::tan(radians(Frame->FovAngle) * 0.5);
	RFX2 = 2.0f * RProjZ / Frame->FX;
	RFY2 = 2.0f * RProjZ * Aspect / Frame->FY;

	SceneViewport = {};
	SceneViewport.X = (float)Frame->XB;
	SceneViewport.Y = (float)(CurrentSizeY - Frame->YB - Frame->Y);
	SceneViewport.Width = (float)Frame->X;
	SceneViewport.Height = (float)Frame->Y;
	SceneViewport.MinDepth = 0.1f;
	SceneViewport.MaxDepth = 1.0f;
	SetViewport(SceneViewport);

	SceneConstants.ObjectToProjection = mat4::frustum(-RProjZ, RProjZ, -Aspect * RProjZ, Aspect * RProjZ, 1.0f, 32768.0f, handedness::left, clipzrange::negative_positive_w);

	// TBD; do this or do like UE1 does and do the transform on the CPU?
	// maybe optionally do one or the other? transform on CPU can be super slow --Xaleros
	SceneConstants.ObjectToProjection = SceneConstants.ObjectToProjection * Frame->WorldToView * Frame->ObjectToWorld;

	SceneConstants.ObjectToView = Frame->WorldToView * Frame->ObjectToWorld;
	SceneConstants.NearClip = Frame->NearClip;
	SceneConstants.PortalClip = Frame->PortalClip;

	UploadSceneConstants();
}

void GLRenderDevice::SetBufferData(GLenum target, GLenum usage, GLBuffer* buffer, const void* data, size_t size)
{
	glFrameCounters.ubo++;
	glBindBuffer(target, buffer->Handle);
	glBufferData(target, size, data, usage);
}

void GLRenderDevice::SetBlendState(GLBlendState* blendState, const float* blendConstants)
{
	if (blendState->desc.IndependentBlendEnable)
	{
		// To do: this might require OpenGL 4.0 - glBlendFuncSeparatei does, not sure about glEnablei(GL_BLEND)
		for (int i = 0; i < 2; i++)
		{
			const GLBlendDesc::Target& target = blendState->desc.RenderTarget[i];
			GLboolean maskValue = target.RenderTargetWriteMask ? GL_TRUE : GL_FALSE;
			glColorMaski(i, maskValue, maskValue, maskValue, maskValue);
			if (target.BlendEnable)
			{
				glEnablei(GL_BLEND, i);
				glBlendEquationSeparatei(i, target.BlendOp, target.BlendOpAlpha);
				glBlendFuncSeparatei(i, target.SrcBlend, target.DestBlend, target.SrcBlendAlpha, target.DestBlendAlpha);
			}
			else
			{
				glDisablei(GL_BLEND, i);
			}
		}
	}
	else
	{
		const GLBlendDesc::Target& target = blendState->desc.RenderTarget[0];
		GLboolean maskValue = target.RenderTargetWriteMask ? GL_TRUE : GL_FALSE;
		glColorMask(maskValue, maskValue, maskValue, maskValue);
		if (target.BlendEnable)
		{
			glEnable(GL_BLEND);
			glBlendEquationSeparate(target.BlendOp, target.BlendOpAlpha);
			glBlendFuncSeparate(target.SrcBlend, target.DestBlend, target.SrcBlendAlpha, target.DestBlendAlpha);
		}
		else
		{
			glDisable(GL_BLEND);
		}
	}

	if (blendConstants)
		glBlendColor(blendConstants[0], blendConstants[1], blendConstants[2], blendConstants[3]);
}

void GLRenderDevice::SetDepthStencilState(GLDepthStencilState* depthStencilState, int stencilRef)
{
	if (depthStencilState->desc.DepthEnable)
		glEnable(GL_DEPTH_TEST);
	else
		glDisable(GL_DEPTH_TEST);

	glDepthFunc(depthStencilState->desc.DepthFunc);
	glDepthMask(depthStencilState->desc.DepthWriteMask ? GL_TRUE : GL_FALSE);

	if (depthStencilState->desc.StencilEnable)
	{
		glEnable(GL_STENCIL_TEST);
		glStencilFunc(depthStencilState->desc.StencilFunc, stencilRef, depthStencilState->desc.StencilMask);
		glStencilOp(depthStencilState->desc.StencilFailOp, depthStencilState->desc.StencilDepthFailOp, depthStencilState->desc.StencilPassOp);
	}
	else
	{
		glDisable(GL_STENCIL_TEST);
	}
}

void GLRenderDevice::SetRasterizerState(GLRasterizerState* rasterizerState)
{
	if (rasterizerState->desc.CullEnable)
		glEnable(GL_CULL_FACE);
	else
		glDisable(GL_CULL_FACE);

	// The y flip of DrawToBackBuffer mirrors the winding too
	glFrontFace(rasterizerState->desc.FrontCounterClockwise != DrawToBackBuffer ? GL_CCW : GL_CW);

	if (rasterizerState->desc.DepthClipEnable)
		glEnable(GL_DEPTH_CLAMP);
	else
		glDisable(GL_DEPTH_CLAMP);

	if (rasterizerState->desc.MultisampleEnable)
		glEnable(GL_MULTISAMPLE);
	else
		glDisable(GL_MULTISAMPLE);

	if (rasterizerState->desc.DepthBias != 0)
	{
		glEnable(GL_POLYGON_OFFSET_FILL);
		glPolygonOffset(rasterizerState->desc.SlopeScaledDepthBias, (GLfloat)rasterizerState->desc.DepthBias);
	}
	else
	{
		glDisable(GL_POLYGON_OFFSET_FILL);
	}
}

void GLRenderDevice::SetUniformBuffers(int start, int count, GLBuffer** buffers)
{
	for (int i = 0; i < count; i++)
	{
		glBindBufferBase(GL_UNIFORM_BUFFER, start + i, buffers[i] ? buffers[i]->Handle : 0);
	}
}

void GLRenderDevice::SetTextures(int start, int count, GLTexture** textures)
{
	for (int i = 0; i < count; i++)
	{
		glActiveTexture(GL_TEXTURE0 + start + i);
		glBindTexture(GL_TEXTURE_2D, textures[i] ? textures[i]->Handle : 0);
	}
	glActiveTexture(GL_TEXTURE0);
}

void GLRenderDevice::SetSamplers(int start, int count, GLSampler** samplers)
{
	for (int i = 0; i < count; i++)
	{
		glBindSampler(start + i, samplers[i] ? samplers[i]->Handle : 0);
	}
}

void GLRenderDevice::SetViewport(const GLViewport& viewport)
{
	float s = ViewportScale;
	float y = DrawToBackBuffer ? viewport.Y : CurrentSizeY - viewport.Y - viewport.Height; // see UploadSceneConstants
	glViewport((GLint)std::round(viewport.X * s), (GLint)std::round(y * s), (GLsizei)std::round(viewport.Width * s), (GLsizei)std::round(viewport.Height * s));
	glDepthRange((GLdouble)viewport.MinDepth, (GLdouble)viewport.MaxDepth);
}

void GLRenderDevice::PrecacheTexture(TextureInfo& Info, uint32_t PolyFlags)
{
	PolyFlags = ApplyPrecedenceRules(PolyFlags);
	Textures->GetTexture(&Info, !!(PolyFlags & PF_Masked));
}

void GLRenderDevice::ClearTextureCache()
{
	Textures->ClearCache();
}

bool GLRenderDevice::SupportsTextureFormat(TextureFormat Format)
{
	return Uploads->SupportsTextureFormat(Format);
}

void GLRenderDevice::UpdateTextureRect(TextureInfo& Info, int U, int V, int UL, int VL)
{
	Textures->UpdateTextureRect(&Info, U, V, UL, VL);
}

void GLRenderDevice::AddDrawBatch()
{
	if (Batch.SceneIndexStart != SceneIndexPos)
	{
		Batch.SceneIndexEnd = SceneIndexPos;
		QueuedBatches.push_back(Batch);
		Batch.SceneIndexStart = SceneIndexPos;
		Batch.HasFlags = false;
		Batch.FlagsMixed = false;
	}
}

void GLRenderDevice::DrawBatches(bool nextBuffer)
{
	AddDrawBatch();
	glFrameCounters.flushes++;
	if (QueuedBatches.empty())
		glFrameCounters.emptyFlushes++;
	glFrameCounters.draws += (int)QueuedBatches.size();

	ThrowIfGLError("DrawBatches failed (before draw)");

	UnmapVertices();

	for (const DrawBatchEntry& entry : QueuedBatches)
		DrawEntry(entry);
	QueuedBatches.clear();

	ThrowIfGLError("DrawBatches failed (after draw)");

	// glMapBufferRange rejects a zero-length range, and a buffer filled to its last element has no
	// range left to map. Everything queued has just been drawn, so continue in a fresh buffer.
	if (GLSceneVertexPos >= (size_t)SceneVertexBufferSize || SceneIndexPos >= (size_t)SceneIndexBufferSize)
		nextBuffer = true;

	MapVertices(nextBuffer);

	Batch.SceneIndexStart = SceneIndexPos;
}

// The scene shader handles every kind of surface with branches on per-vertex flags. On GPUs with a weak
// shader compiler or little register space that costs a lot per pixel (PowerVR: ~500 instructions and 43
// temps per pixel). When all vertices of a batch have the same flags, use a variant compiled with those
// flags as a constant: the unused paths fold away. SE_GL_NO_SPECIALIZE=1 turns this off.
GLProgram* GLRenderDevice::GetSpecializedProgram(GLProgram* program, const DrawBatchEntry& entry)
{
	static const bool disabled = std::getenv("SE_GL_NO_SPECIALIZE") != nullptr;
	if (disabled || !entry.HasFlags || entry.FlagsMixed)
		return program;

	std::vector<std::string> defines;
	if (program == ScenePass.ShaderProgram.get())
		;
	else if (program == ScenePass.ShaderProgramAlphaTest.get())
		defines.push_back("ALPHATEST");
	else if (program == ScenePass.ShaderProgramDepthClear.get())
		defines.push_back("DEPTHCLEAR");
	else
		return program;

	// Measurement aid: SE_GL_HEAVY=<categories> adds EXP_HEAVY (a fixed amount of extra shader work) to
	// the draws of those categories, to see from the GPU time how many layers each category shades.
	// Categories: opaque, occlude, trans, mod, highlight, masked, stencil, depthclear.
	static const std::string heavyList = []() { const char* e = std::getenv("SE_GL_HEAVY"); return e ? std::string(",") + e + "," : std::string(); }();
	// SE_GL_LIGHT=<categories>: the opposite, the SIMPLE_SCENE shader (texture * color) for those categories.
	static const std::string lightList = []() { const char* e = std::getenv("SE_GL_LIGHT"); return e ? std::string(",") + e + "," : std::string(); }();
	bool heavy = false, light = false;
	if (!heavyList.empty() || !lightList.empty())
	{
		const ScenePipelineState* p = entry.Pipeline;
		std::string cat;
		int index = -1;
		if (p >= ScenePass.Pipelines && p < ScenePass.Pipelines + 33) index = (int)(p - ScenePass.Pipelines);
		else if (p >= ScenePass.TilePipelines && p < ScenePass.TilePipelines + 33) index = (int)(p - ScenePass.TilePipelines);
		if (p >= ScenePass.StencilPipelines && p < ScenePass.StencilPipelines + 3) cat = (p - ScenePass.StencilPipelines) == 2 ? "depthclear" : "stencil";
		else if (index >= 0 && index < 32)
		{
			if (index & 16) cat = "masked";
			else if ((index & 3) == 0) cat = "trans";
			else if ((index & 3) == 1) cat = "mod";
			else if ((index & 3) == 2) cat = "highlight";
			else if ((index & 3) == 3) cat = (index & 8) ? "occlude" : "opaque";
		}
		heavy = !cat.empty() && heavyList.find("," + cat + ",") != std::string::npos;
		light = !cat.empty() && lightList.find("," + cat + ",") != std::string::npos;
	}

	auto& specialized = SpecializedPrograms[{ program, entry.Flags | (heavy ? 0x80000000u : 0u) | (light ? 0x40000000u : 0u) }];
	if (!specialized)
	{
		if (heavy)
			defines.push_back("EXP_HEAVY");
		if (light)
			defines.push_back("SIMPLE_SCENE");
		defines.push_back("CONST_FLAGS " + std::to_string(entry.Flags) + "u");
		auto fragmentShader = CreateFragmentShader("ScenePass.SpecializedPixelShader", "shaders/Scene.frag", defines);
		specialized = CreateProgram("ScenePass.SpecializedProgram", ScenePass.VertexShader, fragmentShader);
	}
	return specialized.get();
}

void GLRenderDevice::DrawEntry(const DrawBatchEntry& entry)
{
	size_t icount = entry.SceneIndexEnd - entry.SceneIndexStart;

	GLTexture2D* views[4] =
	{
		entry.Tex->Texture.get(),
		entry.Lightmap->Texture.get(),
		entry.Macrotex->Texture.get(),
		entry.Detailtex->Texture.get()
	};

	GLSampler* samplers[4] =
	{
		ScenePass.Samplers[entry.TexSamplerMode].get(),
		ScenePass.Samplers[0].get(),
		ScenePass.Samplers[entry.MacrotexSamplerMode].get(),
		ScenePass.DetailSamplers[entry.DetailtexSamplerMode].get()
	};

	if (SceneViewport.MinDepth != entry.Pipeline->MinDepth || SceneViewport.MaxDepth != entry.Pipeline->MaxDepth)
	{
		SceneViewport.MinDepth = entry.Pipeline->MinDepth;
		SceneViewport.MaxDepth = entry.Pipeline->MaxDepth;
		SetViewport(SceneViewport);
	}

	glUseProgram(GetSpecializedProgram(entry.Pipeline->ShaderProgram, entry)->Handle);
	SetSamplers(0, 4, samplers);
	SetTextures(0, 4, views);
	SetBlendState(entry.Pipeline->BlendState.get(), entry.BlendConstants);
	SetDepthStencilState(entry.Pipeline->DepthStencilState.get(), StencilRef);
	SetRasterizerState(entry.Pipeline->RasterizerState[SceneBuffers.Multisample > 1]);

	glDrawElements(entry.Pipeline->PrimitiveTopology, (GLsizei)icount, GL_UNSIGNED_INT, (void*)(entry.SceneIndexStart * sizeof(uint32_t)));
	Stats.DrawCalls++;
}

void GLRenderDevice::SetDebugName(GLenum type, GLuint handle, const char* name)
{
	// Note: only exists in OpenGL 4.3 or if GL_KHR_debug extension is reported
	if (UseDebugLayer && glObjectLabel)
	{
		// OpenGL sucks!
		GLint maxlength = 0;
		glGetIntegerv(GL_MAX_LABEL_LENGTH, &maxlength);
		glObjectLabel(type, handle, (GLsizei)std::min((GLint)strlen(name), maxlength), name);
	}
}

std::shared_ptr<GLBlendState> GLRenderDevice::CreateBlendState(const GLBlendDesc& desc)
{
	return std::make_shared<GLBlendState>(desc);
}

std::shared_ptr<GLRasterizerState> GLRenderDevice::CreateRasterizerState(const GLRasterizerDesc& desc)
{
	return std::make_shared<GLRasterizerState>(desc);
}

std::shared_ptr<GLDepthStencilState> GLRenderDevice::CreateDepthStencilState(const GLDepthStencilDesc& desc)
{
	return std::make_shared<GLDepthStencilState>(desc);
}

std::shared_ptr<GLBuffer> GLRenderDevice::CreateBuffer(GLenum target, GLenum usage, const void* data, size_t size, const char* debugName)
{
	auto buffer = std::make_shared<GLBuffer>();
	glBindBuffer(target, buffer->Handle);
	SetDebugName(buffer, debugName);
	glBufferData(target, size, data, usage);
	ThrowIfGLError((std::string("CreateBuffer failed for ") + debugName).c_str());
	return buffer;
}

std::shared_ptr<GLProgram> GLRenderDevice::CreateProgram(const std::string& programName, std::shared_ptr<GLVertexShader> vertexShader, std::shared_ptr<GLFragmentShader> fragmentShader)
{
	auto program = std::make_shared<GLProgram>();
	SetDebugName(program, programName.c_str());
	glAttachShader(program->Handle, vertexShader->Handle);
	glAttachShader(program->Handle, fragmentShader->Handle);
	glLinkProgram(program->Handle);
	GLint status = GL_FALSE;
	glGetProgramiv(program->Handle, GL_LINK_STATUS, &status);
	if (status == GL_FALSE)
	{
		GLint length = 0;
		glGetProgramiv(program->Handle, GL_INFO_LOG_LENGTH, &length);
		std::string log;
		log.resize(length);
		glGetProgramInfoLog(program->Handle, length, &length, log.data());
		log.resize(length);
		throw std::runtime_error("Could not link program'" + programName + "':" + log);
	}
	return program;
}

std::shared_ptr<GLVertexShader> GLRenderDevice::CreateVertexShader(const std::string& shaderName, const std::string& filename, const std::vector<std::string> defines)
{
	auto shader = std::make_shared<GLVertexShader>();
	SetDebugName(shader, shaderName.c_str());
	CompileGlsl(shader.get(), filename, defines);
	return shader;
}

std::shared_ptr<GLFragmentShader> GLRenderDevice::CreateFragmentShader(const std::string& shaderName, const std::string& filename, const std::vector<std::string> defines)
{
	auto shader = std::make_shared<GLFragmentShader>();
	SetDebugName(shader, shaderName.c_str());
	CompileGlsl(shader.get(), filename, defines);
	return shader;
}

void GLRenderDevice::CompileGlsl(GLShader* shader, const std::string& filename, const std::vector<std::string> defines)
{
	std::string code = "#version 420\r\n";
	for (const std::string& define : defines)
	{
		code += "#define ";
		code += define;
		code += "\r\n";
	}
	code += "#line 1\r\n";
	if (std::getenv("SE_GL_SIMPLE_SCENE"))
		code += "#define SIMPLE_SCENE\r\n";
	// Lightmaps stored as RGBA8 are 0-1 already: no clamp needed in the scene shader
	if (GLTextureUploader::LightmapsAsRGBA8())
		code += "#define LIGHTMAP_UNORM\r\n";

	// Experiment switches: SE_GL_DEFINES=A,B,C adds #define A ... to every shader
	if (const char* extra = std::getenv("SE_GL_DEFINES"))
	{
		std::string list = extra;
		size_t start = 0;
		while (start < list.size())
		{
			size_t end = list.find(',', start);
			if (end == std::string::npos)
				end = list.size();
			if (end > start)
				code += "#define " + list.substr(start, end - start) + "\r\n";
			start = end + 1;
		}
	}
	code += GLFileResource::readAllText(filename);

	GLchar* source = (GLchar*)code.data();
	GLint length = (GLint)code.size();
	glShaderSource(shader->Handle, 1, &source, &length);
	glCompileShader(shader->Handle);

	GLint status = GL_FALSE;
	glGetShaderiv(shader->Handle, GL_COMPILE_STATUS, &status);
	if (status == GL_FALSE)
	{
		GLint length = 0;
		glGetShaderiv(shader->Handle, GL_INFO_LOG_LENGTH, &length);
		std::string log;
		log.resize(length);
		glGetShaderInfoLog(shader->Handle, length, &length, log.data());
		log.resize(length);
		throw std::runtime_error("Could not compile shader '" + filename + "':" + log);
	}
}
