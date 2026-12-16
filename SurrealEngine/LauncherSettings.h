#pragma once

enum class RenderDeviceType
{
	Vulkan,
	D3D11,
	D3D12,
	OpenGL
};

enum class AntialiasMode
{
	Off,
	MSAA2x,
	MSAA4x
};

enum class LightMode
{
	Normal,
	OneX,
	BrighterActors
};

enum class GammaMode
{
	D3D9,
	XOpenGL
};

enum class AudioDeviceType
{
	NullAudio,
	OpenAL,
	AudioPlayer,
};

enum class AudioOutputRate
{
	OR_11025Hz,
	OR_22050Hz,
	OR_44100Hz,
	OR_48000Hz
};

class LauncherSettings
{
public:
	static LauncherSettings& Get();
	void Save();

	struct
	{
#ifdef __HAIKU__
		// Haiku has no Vulkan ICD available, so default to OpenGL instead.
		RenderDeviceType Type = RenderDeviceType::OpenGL;
#else
		RenderDeviceType Type = RenderDeviceType::Vulkan;
#endif
		bool UseVSync = true;
		AntialiasMode Antialias = AntialiasMode::MSAA4x;
		LightMode Light = LightMode::Normal;
#ifdef __HAIKU__
		// The D3D9 gamma curve is too dark when paired with the OpenGL render
		// device we default to on Haiku (no Vulkan available); XOpenGL is the
		// curve meant for it.
		GammaMode Gamma = GammaMode::XOpenGL;
#else
		GammaMode Gamma = GammaMode::D3D9;
#endif
		bool GammaCorrectScreenshots = false;
		bool Hdr = false;
		int HdrScale = 128;
		bool Bloom = false;
		int BloomAmount = 128;
		bool UseDebugLayer = false;
	} RenderDevice;

	struct
	{
		AudioDeviceType Type = AudioDeviceType::OpenAL;
		AudioOutputRate OutputRate = AudioOutputRate::OR_44100Hz;
		bool UseFilter = true;
		bool UseSurround = true;
		bool UseStereo = true;
		bool UseSpatial = true;
		bool UseReverb = true;
		bool Use3DHardware = true;
		bool ReverseStereo = false;
	} AudioDevice;

	struct
	{
		Array<std::string> SearchList;
		int LastSelected = -1;
	} Games;

private:
	LauncherSettings();
};
