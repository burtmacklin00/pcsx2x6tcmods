// TC mods (NF): Cobra true 16:9, renderer side. After the Cobra The Arcade PC port by davidptrssvea
// (GPL-3.0; its GSDevice11.cpp), which uses this same renderer and texture fingerprint (safeKeys).
//  - HUD pieces (told apart by their texture) keep their shape instead of being stretched a third wider.
//    The port keeps them all in the middle; here the score and gauge go to the left edge and the life
//    and time to the right edge, the same as the other games (NF).
//  - The cockpit in story 2-2 is a near-field model of its own: the camera's widening is undone for it.
namespace cbrhud {
static bool is_hud(unsigned key)
{
	switch (key)
	{
		case 0x3541555du: case 0x28550333u: case 0xf70b46c2u: case 0x3023aa65u: case 0x78c7debau: case 0xb673409eu:
		case 0xd7382844u: case 0x4483e85bu: case 0x863ed803u: case 0x10d80dc5u: case 0x5a7386c9u: case 0x89ceb3f1u:
		case 0x6b6f1b3fu: case 0x02f64734u: case 0x0dd10985u: case 0xf79a0e11u: case 0x9f418007u: case 0x0d022ea7u:
		case 0xe2b0eaedu: case 0x1befa01bu: case 0x54da077cu: case 0xa1fe60cbu: case 0x06834ae5u: case 0x72c91bdcu:
		case 0x9bb28965u: case 0xb74ca792u: case 0xc33d251du: case 0xa5b2c4c7u: case 0x14dae969u: case 0xb7e917c5u:
			return true;
		default:
			return false;
	}
}
static bool is_cockpit(unsigned key, GSVector2i size)
{
	switch (key)
	{
		case 0x684b9449u: case 0x76975c00u: case 0x607fea08u: case 0x3c401025u: case 0xec844eceu: return size.x == 128 && size.y == 64;
		case 0x1d2a964bu: case 0x5e632cd2u: return size.x == 64 && size.y == 32;
		case 0xae0f4d05u: case 0x3e3bfcacu: return size.x == 32 && size.y == 16;
		case 0xc1415fd7u: case 0x9e8a82edu: return size.x == 64 && size.y == 64;
		default: return false;
	}
}
// true = the draw was sent on changed
template <class Submit>
bool draw(GSHWDrawConfig& config, Submit submit)
{
	constexpr float sx = 0.75f;
	if (!config.tex || !config.verts || !config.nverts || !(config.rt || config.ds))
		return false;
	const auto it = safeKeys.find(config.tex);
	const unsigned key = it == safeKeys.end() ? 0u : it->second;
	const GSVector2i tsize = config.tex->GetSize();
	const GSVector2i surface = (config.rt ? config.rt : config.ds)->GetSize();
	const double ratio = surface.x * config.cb_vs.vertex_scale.x * 8.0;
	const int k = static_cast<int>(std::lround(ratio));
	const GSVector4i area = config.drawarea, clip = config.scissor;
	if (k < 1 || k > 8 || std::abs(ratio - k) >= .02)
		return false;
	if (!config.ps.fst)
	{
		if (config.pal || !config.rt || config.nverts < 3 || config.verts[0].XYZ.Z <= 600000u || !key || !is_cockpit(key, tsize) ||
			clip.x < 0 || clip.z > 640 * k || clip.w > 224 * k)
			return false;
		GSHWDrawConfig d = config;
		auto& vs = d.cb_vs;
		const float centre = 5120.f * vs.vertex_scale.x, wide = 1.f / sx;
		vs.vertex_scale.x *= wide;
		vs.vertex_offset.x = (vs.vertex_offset.x - 1.f) * wide + 1.f - (1.f - wide) * centre;
		d.drawarea.x = std::max(d.scissor.x, static_cast<int>(std::floor(320 * k + (area.x - 320 * k) * wide)));
		d.drawarea.z = std::min(d.scissor.z, static_cast<int>(std::ceil(320 * k + (area.z - 320 * k) * wide)));
		if (d.drawarea.z <= d.drawarea.x)
			return true;
		submit(d);
		config.colclip_update_area = d.colclip_update_area;
		return true;
	}
	// check-up: the flat pictures seen, once each, so the list above can be checked against this emulator
	{
		static std::unordered_set<unsigned> seen;
		if (seen.size() < 160 && seen.insert(key ^ (static_cast<unsigned>(tsize.x) << 20)).second)
			Console.WriteLn("[TC Wide] Cobra flat picture: key=%08x tex=%dx%d pal=%d verts=%u area=%d,%d,%d,%d of %dx%d known=%d",
				key, tsize.x, tsize.y, config.pal ? 1 : 0, config.nverts, area.x / k, area.y / k, area.z / k, area.w / k, surface.x / k, surface.y / k,
				is_hud(key) ? 1 : 0);
	}
	if (!key || !is_hud(key) || config.pal || clip.x < 0 || clip.z > 640 * k || clip.y < 0 || clip.w > 224 * k || clip.z <= clip.x ||
		clip.w <= clip.y || area.x < 0 || area.z > 640 * k || area.z <= area.x || area.y < 0 || area.w > 224 * k || area.w <= area.y)
		return false;
	// where it goes: 0 = left edge, 1 = middle, 2 = right edge
	int place = 1;
	if (area.z - area.x < 400 * k)
	{
		if (area.z <= 338 * k)
			place = 0;
		else if (area.x >= 330 * k)
			place = 2;
	}
	GSHWDrawConfig d = config;
	auto& vs = d.cb_vs;
	const float edge = 640.f * k * (1.f - sx) * .5f, off = edge * place;
	const float shift = static_cast<float>(off) / edge * 5120.f * vs.vertex_scale.x;
	vs.vertex_scale.x *= sx;
	vs.vertex_offset.x = (vs.vertex_offset.x - 1.f) * sx + 1.f - (1.f - sx) * shift;
	const auto map = [&](int a) { return static_cast<int>(off) + static_cast<int>(a * sx); };
	d.scissor.x = map(clip.x);
	d.scissor.z = map(clip.z + 1);
	d.drawarea.x = map(area.x);
	d.drawarea.z = map(area.z + 1);
	submit(d);
	config.colclip_update_area = d.colclip_update_area;
	return true;
}
}
