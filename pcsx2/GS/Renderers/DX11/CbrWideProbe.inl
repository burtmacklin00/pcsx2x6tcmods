// TC mods (NF): Cobra true 16:9 check-up. The orange shot burst is drawn three quarters of the way out
// to where the gun points, in this emulator and in the Cobra PC port alike. For the first few shots
// fired well off-centre, list what the game draws in the frames right after: texture fingerprint,
// size and where on the picture, so the burst's pictures can be picked out and moved.
namespace cbrprobe {
static void note(const GSHWDrawConfig& c)
{
	static u64 shot_seen = 0, logged_tick = 0;
	static unsigned shots = 0, lines = 0;
	static std::vector<u64> seen;
	const u64 shot = g_cbr_shot_tick.load(std::memory_order_relaxed);
	const u64 now = g_tc4_tick.load(std::memory_order_relaxed);
	if (!shot || now < shot || now > shot + 14 || !c.tex || !c.rt || !c.verts || !c.nverts)
		return;
	const float gx = g_cbr_shot_x.load(std::memory_order_relaxed), gy = g_cbr_shot_y.load(std::memory_order_relaxed);
	if (shot != shot_seen)
	{
		if (shots >= 20 || std::abs(gx - 0.5f) < 0.22f || gx <= 0.f || gx >= 1.f)
			return;
		shot_seen = shot;
		shots++;
		lines = 0;
		seen.clear();
		Console.WriteLn("[TC Wide] Cobra shot %u: gun at %.3f,%.3f of the picture; burst expected near %.3f across (crosshair %.3f).",
			shots, gx, gy, 0.5f + (gx - 0.5f) * 0.75f, gx);
	}
	if (lines >= 60)
		return;
	const GSVector2i rt = c.rt->GetSize();
	const GSVector4i a = c.drawarea;
	const float w = static_cast<float>(a.z - a.x) / rt.x, h = static_cast<float>(a.w - a.y) / rt.y;
	if (w <= 0.f || h <= 0.f || w > 0.45f || h > 0.7f)
		return; // whole-picture passes and big scenery
	const auto it = safeKeys.find(c.tex);
	const unsigned key = it == safeKeys.end() ? 0u : it->second;
	const float cx = (a.x + a.z) * 0.5f / rt.x, cy = (a.y + a.w) * 0.5f / rt.y;
	// second pass: the first list filled up with scenery. Keep only what is drawn level with the gun and
	// either where the burst was seen (three quarters of the way out) or at the crosshair itself.
	const float ex = 0.5f + (gx - 0.5f) * 0.75f;
	const bool at_burst = a.x <= (ex + 0.03f) * rt.x && a.z >= (ex - 0.03f) * rt.x;
	const bool at_cross = a.x <= (gx + 0.03f) * rt.x && a.z >= (gx - 0.03f) * rt.x;
	if (!(a.y <= (gy + 0.06f) * rt.y && a.w >= (gy - 0.06f) * rt.y) || !(at_burst || at_cross) || w > 0.3f || h > 0.45f)
		return;
	// one line per picture and rough place, per shot
	const u64 id = (static_cast<u64>(key) << 16) ^ (static_cast<u64>(now - shot) << 8) ^ (at_burst ? 1u : 0u) ^ (at_cross ? 2u : 0u);
	for (u64 s : seen)
		if (s == id)
			return;
	seen.push_back(id);
	lines++;
	(void)logged_tick;
	Console.WriteLn("[TC Wide] Cobra draw +%u: key=%08x tex=%dx%d verts=%u flat=%d blend=%08x depth=%02x centre=%.3f,%.3f size=%.3fx%.3f at_burst=%d at_crosshair=%d rt=%dx%d",
		static_cast<unsigned>(now - shot), key, c.tex->GetWidth(), c.tex->GetHeight(), c.nverts, c.ps.fst ? 1 : 0, c.blend.key,
		static_cast<unsigned>(c.depth.key), cx, cy, w, h, at_burst ? 1 : 0, at_cross ? 1 : 0, rt.x, rt.y);
}
}
