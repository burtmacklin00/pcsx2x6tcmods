// TC mods (NF): Cobra true 16:9, renderer side. After the Cobra The Arcade PC port by davidptrssvea
// (GPL-3.0; its GSDevice11.cpp), which uses this same renderer and texture fingerprint (safeKeys).
//  - HUD pieces (told apart by their texture) keep their shape instead of being stretched a third wider.
//    They stay together in the middle of the wide picture, as in the port, except the score group,
//    which goes into the top corner (NF).
//  - The cockpit in story 2-2 is a near-field model of its own: the camera's widening is undone for it.
namespace cbrhud {
static constexpr bool cbr_hud_edges = false;
static bool is_hud(unsigned key)
{
	switch (key)
	{
		case 0x3541555du: case 0x28550333u: case 0xf70b46c2u: case 0x3023aa65u: case 0x78c7debau: case 0xb673409eu:
		case 0xd7382844u: case 0x4483e85bu: case 0x863ed803u: case 0x10d80dc5u: case 0x5a7386c9u: case 0x89ceb3f1u:
		case 0x6b6f1b3fu: case 0x02f64734u: case 0x0dd10985u: case 0xf79a0e11u: case 0x9f418007u: case 0x0d022ea7u:
		case 0xe2b0eaedu: case 0x1befa01bu: case 0x54da077cu: case 0xa1fe60cbu: case 0x06834ae5u: case 0x72c91bdcu:
		case 0x9bb28965u: case 0xb74ca792u: case 0xc33d251du: case 0xa5b2c4c7u: case 0x14dae969u: case 0xb7e917c5u:
		case 0x80219e89u: // (NF) a boss's life bar fill: not in the port's list, so it was stretched out of its frame
		case 0xa2b1c0b0u: // (NF) a text piece inside the bottom HUD row that was not in the list either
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
// (The port also stretches story movies to the full height; left out at the user's request: the black
// bars, with the skip hint in the top one, suit the wide screen.)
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
	// The orange shot burst. The game places it from the gun position with a calculation of its own that
	// the wide camera does not reach, so it was drawn three quarters of the way out from the middle of the
	// screen to the crosshair (found by listing what is drawn after a shot: this picture sat at the burst's
	// spot, the small spark at the crosshair). Slide the whole burst sideways onto the crosshair.
	// (0x1f0f46d2 is the right-hand player's blue burst: same picture size, same wrong spot in the after-shot list.)
	if (!config.ps.fst && (key == 0x1cb9267eu || key == 0x1f0f46d2u) && tsize.x == 32 && tsize.y == 32 && config.rt)
	{
		int lo = 65536, hi = -1;
		for (u32 i = 0; i < config.nverts; i++)
		{
			const int x = config.verts[i].XYZ.X;
			lo = std::min(lo, x);
			hi = std::max(hi, x);
		}
		const auto& v0 = config.cb_vs;
		const float cn = (lo + hi) * 0.5f * v0.vertex_scale.x - v0.vertex_offset.x; // -1 left edge .. +1 right edge
		const float move = cn * (1.f / sx - 1.f);
		static u32 said = 0;
		if (said < 12)
		{
			said++;
			Console.WriteLn("[TC Wide] Cobra burst moved from %.3f to %.3f across (verts %u).", (cn + 1.f) * .5f, (cn + move + 1.f) * .5f, config.nverts);
		}
		if (std::isfinite(move) && std::abs(cn) <= 1.2f)
		{
			GSHWDrawConfig d = config;
			d.cb_vs.vertex_offset.x -= move;
			const int px = static_cast<int>(std::lround(move * surface.x * .5f));
			d.drawarea.x = std::clamp(area.x + px - 2, clip.x, clip.z);
			d.drawarea.z = std::clamp(area.z + px + 2, clip.x, clip.z);
			if (d.drawarea.z <= d.drawarea.x)
				return true;
			submit(d);
			config.colclip_update_area = d.colclip_update_area;
			return true;
		}
	}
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
	// (NF) Top right corner, where a boss's life bar is: any small flat picture there is part of that group
	// even if its texture is not in the list, so no layer of the bar is left stretched while the rest moves.
	const bool top_right = area.y >= 0 && area.w <= 70 * k && area.x >= 330 * k && area.z <= 640 * k && tsize.x <= 512 && tsize.y <= 512;
	// HUD pieces are small pictures the game uploaded, never a copy of the screen or a picture drawn into
	if (config.tex->GetType() != GSTexture::Type::Texture || tsize.x > 512 || tsize.y > 512)
		return false;
	if (!key || !(is_hud(key) || top_right) || config.pal || clip.x < 0 || clip.z > 640 * k || clip.y < 0 || clip.w > 224 * k || clip.z <= clip.x ||
		clip.w <= clip.y || area.x < 0 || area.z > 640 * k || area.z <= area.x || area.y < 0 || area.w > 224 * k || area.w <= area.y)
		return false;
	// where it goes: 0 = left edge, 1 = middle, 2 = right edge
	// The whole HUD stays together in the middle, as in the port (the user compared the two and preferred
	// that to gauges at the screen edges, which pulled the life counter away from where it belongs).
	int place = 1;
	// (the user's choice) the score group along the top goes into the screen's corner; the bottom row
	// (gauge, ammo, life, time) stays together in the middle so nothing in it is pulled apart
	// (the user's choice, later) a boss's life bar stays with the middle group, where the arcade picture has
	// it, instead of going into the right-hand corner: its known pieces, and anything unlisted up there
	const bool boss_bar = key == 0x9bb28965u || key == 0xb74ca792u || key == 0xc33d251du || key == 0x80219e89u || !is_hud(key);
	if (boss_bar)
		place = 1;
	else if (area.w <= 70 * k && area.z - area.x < 400 * k)
	{
		if (area.z <= 338 * k)
			place = 0;
		// (Nothing on the right of the top strip goes into the right-hand corner any more: the boss bar has
		// more pieces than the four named above, and the rest were still being sent there, pulling it apart.)
	}
	else if (cbr_hud_edges && area.z - area.x < 400 * k)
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
