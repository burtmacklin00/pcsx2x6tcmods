// HD HUD (NF). Sharper score, life, ammo and other flat 2D pictures in the true 16:9 views.
//
// The games draw their HUD from small pictures (mostly 64 to 512 pixels wide). At a high picture detail
// the 3D scene is sharp but those small pictures are simply stretched, so they look soft next to it.
// Here a picture used by a flat 2D draw is enlarged five times once, with a cubic filter that cannot
// ring at the edge of a letter, and that larger copy is used in its place from then on. The game, its
// memory and the picture's own coordinates are untouched: only which copy the draw reads from changes.
//
// The enlarging filter is the one from the PC ports' HD HUD (tc4_ui.cpp) by davidptrssvea, GPL-3.0.
// Differences here: no list of known pictures is needed (any small picture a flat 2D draw uses qualifies),
// the pixels are read back from the graphics card when first needed instead of being kept from the upload,
// and a picture that keeps changing (streamed text, video) is left alone after a few tries.
#include <unordered_map>
namespace tchd
{
	struct Entry
	{
		wil::com_ptr_nothrow<ID3D11ShaderResourceView> view;
		size_t bytes = 0;
		u32 builds = 0;      // times an enlarged copy has been made for this picture
		bool tried = false;  // nothing more to do until the picture changes
		bool cpu = false;    // filled by an upload from the game (not a copy of the screen)
		u64 last_us = 0;     // when the last enlarged copy was made
	};
	static std::unordered_map<const void*, Entry> map; // graphics thread only
	static size_t total = 0;
	static u64 last_build_us = 0;
	static u32 said = 0;
	static constexpr size_t LIMIT = 320u * 1024u * 1024u;
	static constexpr int SCALE = 5;

	static int Crisp()
	{
		static int level = -1;
		if (level < 0)
		{
			const char* v = std::getenv("TC_HD_HUD_CRISP");
			level = (v && *v >= '0' && *v <= '3') ? *v - '0' : 2;
			Console.WriteLn("[TC HD HUD] crispness %d (0 = smooth ... 3 = sharpest).", level);
		}
		return level;
	}
	static void Drop(Entry& e)
	{
		total -= e.bytes;
		e.bytes = 0;
		e.view.reset();
		e.tried = false;
	}
	// uploaded = true: the game sent new pixels; false with gone = false: something else wrote to it.
	static void Changed(const void* key, bool uploaded, bool gone)
	{
		if (gone)
		{
			auto it = map.find(key);
			if (it != map.end())
			{
				Drop(it->second);
				map.erase(it);
			}
			return;
		}
		if (!g_tc_hd_hud.load(std::memory_order_relaxed))
			return;
		Entry& e = map[key];
		Drop(e);
		e.cpu = uploaded;
	}
	static void Clear()
	{
		map.clear();
		total = 0;
	}

	static bool Upscale(ID3D11Device* device, const std::vector<u8>& data, int w, int h, wil::com_ptr_nothrow<ID3D11ShaderResourceView>& view)
	{
		const int W = SCALE * w, H = SCALE * h;
		// Interpolate at pixel centres so the picture's own coordinates stay valid. The cubic is clamped to
		// its inner pair of pixels, so there is no ringing in the see-through gap between two letters.
		// (NF) Crispness: the smooth cubic alone leaves small pieces (a HUD digit a few dozen pixels high) soft
		// on a large screen. The step between two neighbouring pixels is made steeper, so an edge is about
		// half as wide, still without a hard stair-step and still never past either pixel's own value.
		// TC_HD_HUD_CRISP: 0 = the plain cubic, 1 = a little, 2 = default, 3 = strongest.
		const int crisp = Crisp();
		const auto sample = [crisp](float a, float b, float c, float d, float u) {
			const float v = std::clamp(b + .5f * u * (c - a + u * (2 * a - 5 * b + 4 * c - d + u * (3 * (b - c) + d - a))), std::min(b, c), std::max(b, c));
			if (!crisp || b == c)
				return v;
			const float t = (v - b) / (c - b);
			const auto steep = [](float x) { const float y = 1.f - x; return x * x / (x * x + y * y); };
			const float t2 = steep(t);
			const float t3 = crisp == 1 ? .5f * (t + t2) : crisp == 2 ? t2 : steep(t2);
			return b + (c - b) * t3;
		};
		std::vector<float> rows(static_cast<size_t>(W) * h * 4);
		for (int y = 0; y < h; y++)
			for (int x = 0; x < W; x++)
			{
				const int i = (x + 3) / 5 - 1;
				const float u = ((x + 3) % 5) * .2f;
				const int i0 = std::clamp(i - 1, 0, w - 1), i1 = std::clamp(i, 0, w - 1), i2 = std::clamp(i + 1, 0, w - 1), i3 = std::clamp(i + 2, 0, w - 1);
				const u8* row = data.data() + static_cast<size_t>(4) * y * w;
				for (int k = 0; k < 4; k++)
					rows[4 * (static_cast<size_t>(y) * W + x) + k] = sample(row[4 * i0 + k], row[4 * i1 + k], row[4 * i2 + k], row[4 * i3 + k], u);
			}
		std::vector<u8> out(static_cast<size_t>(W) * H * 4);
		const size_t line = static_cast<size_t>(4) * W;
		for (int y = 0; y < H; y++)
		{
			const int i = (y + 3) / 5 - 1;
			const float u = ((y + 3) % 5) * .2f;
			const float* r0 = rows.data() + line * std::clamp(i - 1, 0, h - 1);
			const float* r1 = rows.data() + line * std::clamp(i, 0, h - 1);
			const float* r2 = rows.data() + line * std::clamp(i + 1, 0, h - 1);
			const float* r3 = rows.data() + line * std::clamp(i + 2, 0, h - 1);
			u8* o = out.data() + line * y;
			for (size_t x = 0; x < line; x++)
				o[x] = static_cast<u8>(sample(r0[x], r1[x], r2[x], r3[x], u) + .5f);
		}
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = W;
		desc.Height = H;
		desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		const D3D11_SUBRESOURCE_DATA init{out.data(), static_cast<UINT>(W * 4), 0};
		wil::com_ptr_nothrow<ID3D11Texture2D> texture;
		return SUCCEEDED(device->CreateTexture2D(&desc, &init, texture.put())) &&
			   SUCCEEDED(device->CreateShaderResourceView(texture.get(), nullptr, view.put()));
	}

	// The enlarged copy for this picture, made now if it is wanted and not there yet. Null = use the original.
	static ID3D11ShaderResourceView* Lookup(GSTexture11* tex, ID3D11Device* device, ID3D11DeviceContext* ctx)
	{
		const auto it = map.find(tex);
		if (it == map.end())
			return nullptr; // never uploaded by the game while this was on
		Entry& e = it->second;
		if (e.tried || !e.cpu)
			return e.view.get();
		LARGE_INTEGER now, freq;
		QueryPerformanceCounter(&now);
		QueryPerformanceFrequency(&freq);
		const u64 us = static_cast<u64>(now.QuadPart) * 1000000ull / static_cast<u64>(freq.QuadPart);
		if (us - e.last_us > 2000000)
			e.builds = 0; // (only a picture that changes again and again within seconds is left alone)
		const int w = tex->GetWidth(), h = tex->GetHeight();
		const size_t bytes = static_cast<size_t>(w) * h * 4 * SCALE * SCALE;
		if (tex->GetType() != GSTexture::Type::Texture || tex->GetFormat() != GSTexture::Format::Color || w < 16 || h < 16 || w > 512 || h > 256 ||
			w * h > 512 * 128 || e.builds >= 4 || total + bytes > LIMIT)
		{
			// too big to be a HUD picture, keeps changing, or the memory set aside for this is used up
			e.tried = true;
			return nullptr;
		}
		// One picture at a time with a short gap, so a screen full of new pictures cannot cause a hitch:
		// the rest stay as they are for a frame or two and are enlarged on their next draws.
		if (us - last_build_us < 6000)
			return nullptr;
		e.tried = true;
		e.builds++;
		e.last_us = us;
		D3D11_TEXTURE2D_DESC sd{};
		sd.Width = w;
		sd.Height = h;
		sd.ArraySize = sd.MipLevels = sd.SampleDesc.Count = 1;
		sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		wil::com_ptr_nothrow<ID3D11Texture2D> staging;
		if (FAILED(device->CreateTexture2D(&sd, nullptr, staging.put())))
			return nullptr;
		ctx->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, static_cast<ID3D11Texture2D*>(*tex), 0, nullptr);
		D3D11_MAPPED_SUBRESOURCE m{};
		if (FAILED(ctx->Map(staging.get(), 0, D3D11_MAP_READ, 0, &m)))
			return nullptr;
		std::vector<u8> data(static_cast<size_t>(w) * h * 4);
		for (int y = 0; y < h; y++)
			std::memcpy(data.data() + static_cast<size_t>(4) * w * y, static_cast<const u8*>(m.pData) + static_cast<size_t>(m.RowPitch) * y, static_cast<size_t>(4) * w);
		ctx->Unmap(staging.get(), 0);
		if (Upscale(device, data, w, h, e.view))
		{
			e.bytes = bytes;
			total += bytes;
			if (said < 40)
			{
				said++;
				Console.WriteLn("[TC HD HUD] picture %dx%d enlarged to %dx%d (%zu in use, %.0f MB)", w, h, w * SCALE, h * SCALE, map.size(), total / 1048576.0);
			}
		}
		QueryPerformanceCounter(&now);
		last_build_us = static_cast<u64>(now.QuadPart) * 1000000ull / static_cast<u64>(freq.QuadPart);
		return e.view.get();
	}
} // namespace tchd

// (called from GSTexture11: an upload, or the picture object going away)
void TcHd_Changed(const void* tex, bool uploaded, bool gone)
{
	tchd::Changed(tex, uploaded, gone);
	// (NF) The HUD fingerprint belongs to the picture the game uploaded. Once the texture is destroyed, or
	// its contents are replaced by a copy of the screen, drop it: the address was being handed out again
	// to the game's screen copies (its blur while fighting a boss), which then carried an old HUD piece's
	// fingerprint and were squeezed like HUD (seen in the log: a 1536x384 screen copy "known" as HUD).
	if (!uploaded)
		safeKeys.erase(tex);
}
void TcHd_Clear()
{
	tchd::Clear();
}
