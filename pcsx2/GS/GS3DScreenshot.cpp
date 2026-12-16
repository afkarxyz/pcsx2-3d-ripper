// SPDX-FileCopyrightText: 2002-2024 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/GS3DScreenshot.h"

#include "GS/GS.h"

#include "common/FileSystem.h"
#include "common/Path.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>

#include "fmt/format.h"

namespace
{
	// PCSX2 disables exceptions (including in fmt). fmt::print would abort on
	// an I/O error; use stdio so the caller can check ferror/fclose instead.
	template <typename... Args>
	void WriteText(std::FILE* file, fmt::format_string<Args...> format, Args&&... args)
	{
		const std::string text = fmt::format(format, std::forward<Args>(args)...);
		std::fwrite(text.data(), 1, text.size(), file);
	}

	// Keys for welding identical vertices. Compared bitwise so that -0.0 and
	// 0.0 (or two NaNs) never end up equal by accident.
	struct VertexKey
	{
		u32 bits[7]; // x, y, z, r, g, b, a

		bool operator==(const VertexKey& other) const
		{
			return std::memcmp(bits, other.bits, sizeof(bits)) == 0;
		}
	};

	std::string JsonEscape(const std::string& s)
	{
		std::string out;
		out.reserve(s.size() + 4);
		for (const char c : s)
		{
			switch (c)
			{
				case '"': out += "\\\""; break;
				case '\\': out += "\\\\"; break;
				case '\n': out += "\\n"; break;
				case '\r': out += "\\r"; break;
				case '\t': out += "\\t"; break;
				default:
					if (static_cast<unsigned char>(c) < 0x20)
						out += fmt::format("\\u{:04x}", static_cast<unsigned char>(c));
					else
						out.push_back(c);
					break;
			}
		}
		return out;
	}

	u32 AppendBinAligned(std::vector<u8>& bin, const void* data, size_t size)
	{
		while ((bin.size() & 3u) != 0)
			bin.push_back(0);
		const u32 offset = static_cast<u32>(bin.size());
		if (size > 0)
		{
			bin.resize(bin.size() + size);
			std::memcpy(bin.data() + offset, data, size);
		}
		return offset;
	}

	struct UVKey
	{
		u32 bits[2];

		bool operator==(const UVKey& other) const
		{
			return std::memcmp(bits, other.bits, sizeof(bits)) == 0;
		}
	};

	template <typename T>
	struct KeyHash
	{
		size_t operator()(const T& key) const
		{
			u64 h = 0xcbf29ce484222325ull;
			for (const u32 b : key.bits)
			{
				h ^= b;
				h *= 0x100000001b3ull;
			}
			return static_cast<size_t>(h ^ (h >> 32));
		}
	};

	u32 FloatBits(float f)
	{
		u32 bits;
		std::memcpy(&bits, &f, sizeof(bits));
		return bits;
	}
} // namespace

bool GS3DScreenshot::IsEmpty() const
{
	return m_tris.empty();
}

void GS3DScreenshot::SetFramebufferSize(int width, int height)
{
	m_fb_width = width;
	m_fb_height = height;
}

void GS3DScreenshot::SetDisplayAspectRatio(float aspect)
{
	if (std::isfinite(aspect) && aspect > 0.1f && aspect < 10.0f)
		m_display_aspect = aspect;
}

void GS3DScreenshot::AddDisplayBlock(u32 block)
{
	if (std::find(m_display_blocks.begin(), m_display_blocks.end(), block) == m_display_blocks.end())
		m_display_blocks.push_back(block);
}

void GS3DScreenshot::BeginDraw(const DrawInfo& info)
{
	Draw draw;
	draw.info = info;
	m_draws.push_back(draw);
	m_stats.draws++;
}

void GS3DScreenshot::SetTextureName(std::string new_name, std::vector<u8> png_bytes, bool has_alpha)
{
	if (m_draws.empty())
		return;

	const u32 next_texture_index = static_cast<u32>(m_textures.size());
	const auto [it, inserted] = m_texture_map.insert({new_name, next_texture_index});
	if (inserted)
	{
		m_textures.push_back(std::move(new_name));
		m_texture_pngs.push_back(std::move(png_bytes));
		m_texture_has_alpha.push_back(has_alpha);
	}
	else if (m_texture_pngs[it->second].empty() && !png_bytes.empty())
	{
		m_texture_pngs[it->second] = std::move(png_bytes);
		m_texture_has_alpha[it->second] = has_alpha;
	}

	m_draws.back().texture_index = it->second;
}

void GS3DScreenshot::SetTextureRegion(const TextureRegion& region, u32 twidth, u32 theight)
{
	if (m_draws.empty())
		return;

	// Translate so the subregion is at the origin, then scale so
	// it fits the unit square.
	Draw& draw = m_draws.back();
	draw.u_offset = -float(region.u_min) / twidth;
	draw.v_offset = -float(region.v_min) / theight;
	draw.u_scale = float(twidth) / (region.u_max - region.u_min + 1);
	draw.v_scale = float(theight) / (region.v_max - region.v_min + 1);
	draw.tex_width = region.Width();
	draw.tex_height = region.Height();
}

void GS3DScreenshot::MarkTextureFailed()
{
	m_stats.texture_failures++;
	if (m_draws.empty())
		return;

	Draw& draw = m_draws.back();
	draw.texture_index = UINT32_MAX;
	draw.info.texture_enabled = false;
}

GS3DScreenshot::TextureRegion GS3DScreenshot::GetTextureRegionForCLAMP(
	GIFRegCLAMP CLAMP, u32 twidth, u32 theight)
{
	// See section 3.4.5 "Texture Wrap Modes" in the GS Manual

	GS3DScreenshot::TextureRegion region;

	for (int i = 0; i < 2; i++)
	{
		// 0 = u direction, 1 = v direction
		const auto WM = i == 0 ? CLAMP.WMS : CLAMP.WMT;
		const u32 MIN = i == 0 ? CLAMP.MINU : CLAMP.MINV;
		const u32 MAX = i == 0 ? CLAMP.MAXU : CLAMP.MAXV;
		const u32 dim = i == 0 ? twidth : theight;

		u32 min, max;

		if (WM == CLAMP_REGION_CLAMP)
		{
			min = MIN;
			max = MAX;
		}
		else if (WM == CLAMP_REGION_REPEAT)
		{
			// The GS manual describes REGION_REPEAT as
			//
			//   u' = (u_int & UMSK) | UFIX
			//   v' = (v_int & VMSK) | VFIX
			//
			// where UMSK/VMSK share the MINU/MINV bits and UFIX/VFIX the
			// MAXU/MAXV bits. If MSK masks off the low n bits and FIX has
			// the low n bits clear, this repeats a rectangle with FIX
			// giving the offset and MSK the width.

			const auto MSK = MIN;
			const auto FIX = MAX;

			if (
				((MSK + 1) & MSK) == 0 && // MSK = 0b00011111
				(FIX & MSK) == 0 // FIX = 0bXXX00000
			)
			{
				min = FIX;
				max = FIX + MSK;
			}
			else
			{
				// Too weird. Fall back to exporting the whole
				// texture. User will have to figure it out.
				min = 0;
				max = dim - 1;
			}
		}
		else // CLAMP_CLAMP or CLAMP_REPEAT
		{
			// Full texture
			min = 0;
			max = dim - 1;
		}

		max = std::min(max, dim - 1);
		min = std::min(min, max);

		(i == 0 ? region.u_min : region.v_min) = min;
		(i == 0 ? region.u_max : region.v_max) = max;
	}

	return region;
}

void GS3DScreenshot::AddTri(const Tri& tri)
{
	if (m_draws.empty())
		return;

	const Draw& draw = m_draws.back();

	for (const auto& v : tri.verts)
	{
		if (!std::isfinite(v.sx) || !std::isfinite(v.sy) || !std::isfinite(v.q) ||
			(draw.info.texture_enabled && (!std::isfinite(v.u) || !std::isfinite(v.v))))
		{
			m_stats.dropped++;
			return;
		}
	}

	// Zero area in screen space and no depth span: the GS would draw nothing.
	const auto& a = tri.verts[0];
	const auto& b = tri.verts[1];
	const auto& c = tri.verts[2];
	const double area2 = (double(b.sx) - a.sx) * (double(c.sy) - a.sy) - (double(b.sy) - a.sy) * (double(c.sx) - a.sx);
	if (area2 == 0.0 && a.z == b.z && b.z == c.z)
	{
		m_stats.dropped++;
		return;
	}

	Draw& current = m_draws.back();
	StoredTri stored;
	stored.draw = static_cast<u32>(m_draws.size() - 1);
	stored.culled = tri.culled;
	for (int i = 0; i < 3; i++)
	{
		stored.verts[i] = tri.verts[i];
		if (current.vertex_count == 0)
		{
			current.q_min = current.q_max = tri.verts[i].q;
			current.z_min = current.z_max = tri.verts[i].z;
			current.sx_min = current.sx_max = tri.verts[i].sx;
			current.sy_min = current.sy_max = tri.verts[i].sy;
		}
		else
		{
			current.q_min = std::min(current.q_min, tri.verts[i].q);
			current.q_max = std::max(current.q_max, tri.verts[i].q);
			current.z_min = std::min(current.z_min, tri.verts[i].z);
			current.z_max = std::max(current.z_max, tri.verts[i].z);
			current.sx_min = std::min(current.sx_min, tri.verts[i].sx);
			current.sx_max = std::max(current.sx_max, tri.verts[i].sx);
			current.sy_min = std::min(current.sy_min, tri.verts[i].sy);
			current.sy_max = std::max(current.sy_max, tri.verts[i].sy);
		}
		current.a_min = std::min(current.a_min, tri.verts[i].a);
		current.rgb_max = std::max({current.rgb_max, tri.verts[i].r, tri.verts[i].g, tri.verts[i].b});
		current.vertex_count++;
		if (draw.info.texture_enabled)
		{
			stored.verts[i].u = (tri.verts[i].u + draw.u_offset) * draw.u_scale;
			stored.verts[i].v = (tri.verts[i].v + draw.v_offset) * draw.v_scale;
		}
		else
		{
			stored.verts[i].u = stored.verts[i].v = 0.0f;
		}
	}
	m_tris.push_back(stored);
	m_stats.triangles++;
}

// The vertex trace cannot be trusted for this (Q is not traced for UV
// draws), so classify every draw from the vertices that were captured.
void GS3DScreenshot::FinalizeDraws()
{
	for (Draw& draw : m_draws)
	{
		if (draw.vertex_count == 0)
			continue;
		const float q_span = draw.q_max - draw.q_min;
		const float q_mag = std::max(std::fabs(draw.q_max), std::fabs(draw.q_min));
		draw.info.q_varies = q_span > q_mag * 1e-5f;
		draw.info.flat = !draw.info.q_varies && draw.z_min == draw.z_max;
		// Untextured pure-black 3D meshes drawn with depth writes disabled are
		// PS2 stencil shadow volumes (e.g. Ultraman FE Rebirth).
		if (!draw.info.shadow_mask && !draw.info.flat && !draw.info.texture_enabled &&
			draw.info.z_write_disabled && draw.rgb_max <= 4)
		{
			draw.info.shadow_mask = true;
		}
	}
}

// Standard PS2 projections produce a depth buffer value that is an affine
// function of 1/w, just like Q. Fit that function from the draws which
// carry a real Q, so that draws using UV coordinates (where Q is unused and
// usually constant) can still be unprojected.
//
// Each draw is fitted on its own first. Skies, HUD elements and effects
// often use a different projection, so a single least squares over the
// whole frame is dominated by them; the per-draw slopes are combined with
// a weighted median instead.
GS3DScreenshot::DepthFit GS3DScreenshot::FitDepth()
{
	DepthFit fit;

	struct DrawFit
	{
		double a, b;
		u32 n;
	};
	std::vector<DrawFit> draw_fits;
	std::vector<double> draw_r2(m_draws.size(), 1.0);

	std::vector<std::pair<double, double>> samples; // (z, q) of the current draw
	for (size_t d = 0; d < m_draws.size(); d++)
	{
		const Draw& draw = m_draws[d];
		if (!draw.info.q_varies || draw.info.flat || draw.z_min == draw.z_max)
			continue;

		samples.clear();
		for (const StoredTri& tri : m_tris)
		{
			if (tri.draw != d)
				continue;
			for (const Vert& v : tri.verts)
			{
				if (v.q > 1e-30f && v.q < 1e30f)
					samples.emplace_back(double(v.z), double(v.q));
			}
		}
		if (samples.size() < 6)
			continue;

		const double n = static_cast<double>(samples.size());
		double sz = 0.0, sq = 0.0;
		for (const auto& [z, q] : samples)
		{
			sz += z;
			sq += q;
		}
		const double mz = sz / n, mq = sq / n;
		double szz = 0.0, sqq = 0.0, szq = 0.0;
		for (const auto& [z, q] : samples)
		{
			const double dz = z - mz, dq = q - mq;
			szz += dz * dz;
			sqq += dq * dq;
			szq += dz * dq;
		}
		if (szz <= 0.0 || sqq <= 0.0)
			continue;

		const double r2 = (szq * szq) / (szz * sqq);
		const double a = szq / szz;
		draw_r2[d] = a > 0.0 ? r2 : 0.0;
		// Larger depth values are nearer on the GS, so the slope must be positive.
		if (r2 < 0.999 || a <= 0.0)
			continue;

		draw_fits.push_back({a, mq - a * mz, static_cast<u32>(samples.size())});
	}

	if (draw_fits.empty())
		return fit;

	// Weighted median of the per-draw slopes and intercepts.
	const auto weighted_median = [&draw_fits](double DrawFit::*member) {
		std::vector<DrawFit> sorted = draw_fits;
		std::sort(sorted.begin(), sorted.end(), [member](const DrawFit& x, const DrawFit& y) { return x.*member < y.*member; });
		double total = 0.0;
		for (const DrawFit& f : sorted)
			total += f.n;
		double acc = 0.0;
		for (const DrawFit& f : sorted)
		{
			acc += f.n;
			if (acc * 2.0 >= total)
				return f.*member;
		}
		return sorted.back().*member;
	};
	fit.a = weighted_median(&DrawFit::a);
	fit.b = weighted_median(&DrawFit::b);
	fit.draws = static_cast<u32>(draw_fits.size());

	// How much of the frame agrees with the combined mapping.
	u32 inliers = 0, total = 0;
	for (const StoredTri& tri : m_tris)
	{
		const Draw& draw = m_draws[tri.draw];
		if (!draw.info.q_varies || draw.info.flat || draw.z_min == draw.z_max)
			continue;
		for (const Vert& v : tri.verts)
		{
			if (!(v.q > 1e-30f && v.q < 1e30f))
				continue;
			total++;
			const double predicted = fit.a * double(v.z) + fit.b;
			if (std::fabs(predicted - double(v.q)) <= 0.1 * double(v.q))
				inliers++;
		}
	}
	fit.samples = total;
	fit.inlier_fraction = total > 0 ? double(inliers) / double(total) : 0.0;
	fit.valid = fit.a > 0.0 && fit.inlier_fraction >= 0.5;

	// With a trustworthy frame-wide mapping, a draw whose own Q and Z do not
	// line up at all (sky domes, lens flares, fades) cannot be unprojected
	// with either; it is treated as a backdrop.
	if (fit.valid)
	{
		for (size_t d = 0; d < m_draws.size(); d++)
		{
			Draw& draw = m_draws[d];
			if (draw.info.q_varies && !draw.info.flat && draw.z_min != draw.z_max && draw_r2[d] < 0.9)
				draw.info.background = true;
		}
	}
	return fit;
}

bool GS3DScreenshot::DumpToFile(const std::string& filename)
{
	FinalizeDraws();
	const DepthFit fit = FitDepth();
	if (GSConfig.Screenshot3DDumpRaw)
		DumpRawCSV(filename);

	const SceneExportData scene = BuildScene(fit);
	m_stats.fov = scene.fov;
	m_stats.fov_method = scene.fov_method;
	m_stats.exported_faces = static_cast<u32>(scene.faces.size());

	const int format = GSConfig.Screenshot3DFormat;
	const bool export_glb = (format == 0 || format == 2);
	const bool export_obj = (format == 1 || format == 2);
	m_stats.output_format = format == 0 ? "GLB" : (format == 1 ? "OBJ" : "GLB+OBJ");

	bool ok = true;
	if (export_glb)
		ok = DumpGLB(filename, scene) && ok;
	if (export_obj)
		ok = DumpMTL(filename) && DumpOBJ(filename, fit, scene) && ok;
	return ok;
}

bool GS3DScreenshot::DumpRawCSV(const std::string& filename) const
{
	const std::string path = Path::Combine(m_dump_dir, filename + ".raw.csv");
	auto file = FileSystem::OpenManagedCFile(path.c_str(), "wb");
	if (!file)
		return false;
	std::FILE* fp = file.get();

	WriteText(fp, "# framebuffer {}x{}\n", m_fb_width, m_fb_height);
	WriteText(fp, "# draw,textured,q_varies,flat,color_mode,frame_block,scissor_x1,scissor_y1,texture\n");
	for (size_t i = 0; i < m_draws.size(); i++)
	{
		const Draw& d = m_draws[i];
		WriteText(fp, "# D,{},{},{},{},{},{},{},{},{}\n", i, d.info.texture_enabled ? 1 : 0, d.info.q_varies ? 1 : 0,
			d.info.flat ? 1 : 0, static_cast<int>(d.info.color_mode), d.info.frame_block, d.info.scissor_x1, d.info.scissor_y1,
			d.texture_index == UINT32_MAX ? "" : m_textures[d.texture_index]);
	}
	WriteText(fp, "draw,tri,culled,sx,sy,z,q,u,v,r,g,b,a\n");
	for (size_t i = 0; i < m_tris.size(); i++)
	{
		const StoredTri& tri = m_tris[i];
		for (const Vert& v : tri.verts)
			WriteText(fp, "{},{},{},{},{},{},{},{},{},{},{},{},{}\n", tri.draw, i, tri.culled ? 1 : 0,
				v.sx, v.sy, v.z, v.q, v.u, v.v, v.r, v.g, v.b, v.a);
	}

	const bool write_ok = std::ferror(fp) == 0;
	return std::fclose(file.release()) == 0 && write_ok;
}

GS3DScreenshot::SceneExportData GS3DScreenshot::BuildScene(const DepthFit& fit)
{
	SceneExportData scene;

	// The PCRTC framebuffer size is unreliable for field-rendered games
	// (it reports the lines read per field, not the lines drawn). Games
	// scissor to the framebuffer they draw, so take the largest reasonable
	// scissor among draws to the displayed targets, and take the principal
	// point from the dominant 3D viewport.
	const auto is_displayed = [this](u32 block) {
		return m_display_blocks.empty() ||
			std::find(m_display_blocks.begin(), m_display_blocks.end(), block) != m_display_blocks.end();
	};
	int fb_w = 0, fb_h = 0;
	struct ViewportKey
	{
		int x0, y0, x1, y1;
		bool operator==(const ViewportKey& o) const { return x0 == o.x0 && y0 == o.y0 && x1 == o.x1 && y1 == o.y1; }
	};
	std::vector<std::pair<ViewportKey, u64>> viewports;
	const int max_reasonable_dim = std::max({1280, m_fb_width, m_fb_height});
	for (const Draw& draw : m_draws)
	{
		if (!is_displayed(draw.info.frame_block))
			continue;
		if (draw.info.scissor_x1 > 0 && draw.info.scissor_x1 <= max_reasonable_dim)
			fb_w = std::max(fb_w, draw.info.scissor_x1);
		if (draw.info.scissor_y1 > 0 && draw.info.scissor_y1 <= max_reasonable_dim)
			fb_h = std::max(fb_h, draw.info.scissor_y1);
		if (!draw.info.flat && !draw.info.background && !draw.info.shadow_mask && draw.vertex_count > 0 &&
			draw.info.scissor_x1 > draw.info.scissor_x0 && draw.info.scissor_y1 > draw.info.scissor_y0 &&
			draw.info.scissor_x1 <= max_reasonable_dim && draw.info.scissor_y1 <= max_reasonable_dim)
		{
			const ViewportKey key{draw.info.scissor_x0, draw.info.scissor_y0, draw.info.scissor_x1, draw.info.scissor_y1};
			bool found = false;
			for (auto& [k, weight] : viewports)
			{
				if (k == key)
				{
					weight += draw.vertex_count;
					found = true;
					break;
				}
			}
			if (!found)
				viewports.emplace_back(key, draw.vertex_count);
		}
	}
	if (fb_w <= 0 || fb_h <= 0)
	{
		fb_w = m_fb_width > 0 ? m_fb_width : 640;
		fb_h = m_fb_height > 0 ? m_fb_height : 448;
	}

	// Intrinsics. The GS has no idea what projection the game used, so the
	// field of view either comes from the settings or is estimated below
	// from orthogonal scene planes or 3D square-texel geometry.
	constexpr double PI = 3.14159265358979323846;
	const bool auto_fov = GSConfig.Screenshot3DFOV <= 0.0f;
	double fov = auto_fov ? 60.0 : std::clamp(GSConfig.Screenshot3DFOV, 5.0f, 175.0f);
	double focal = (fb_w / 2.0) / std::tan(fov * 0.5 * PI / 180.0);
	u32 fov_faces = 0;
	const char* fov_method = auto_fov ? "default" : "manual";
	// The PS2 displays the framebuffer stretched to the target display aspect
	// ratio (typically 4:3, or 16:9 in widescreen mode), so one framebuffer
	// line is this many framebuffer columns tall.
	const double display_aspect = double(m_display_aspect);
	const double y_scale = (double(fb_w) / double(fb_h)) / display_aspect;
	double cx = fb_w / 2.0;
	double cy = fb_h / 2.0;
	if (!viewports.empty())
	{
		const auto best = std::max_element(viewports.begin(), viewports.end(),
			[](const auto& a, const auto& b) { return a.second < b.second; });
		cx = (best->first.x0 + best->first.x1) * 0.5;
		cy = (best->first.y0 + best->first.y1) * 0.5;
	}

	// Fallback for frames with no usable Q at all: assume the depth buffer
	// is proportional to 1/w with far at zero.
	u32 z_max = 0;
	for (const StoredTri& tri : m_tris)
	{
		if (m_draws[tri.draw].info.flat)
			continue;
		for (const Vert& v : tri.verts)
			z_max = std::max(z_max, v.z);
	}
	const double fallback_scale = z_max > 0 ? 1.0 / double(z_max) : 1.0;

	// First pass: 1/w for every vertex, and the nearest/farthest vertices
	// of the frame among the draws with proper depth.
	std::vector<double> inv_w(m_tris.size() * 3);
	double q_near = 0.0;
	double q_far = std::numeric_limits<double>::infinity();
	for (size_t i = 0; i < m_tris.size(); i++)
	{
		const StoredTri& tri = m_tris[i];
		const Draw& draw = m_draws[tri.draw];
		for (int j = 0; j < 3; j++)
		{
			const Vert& v = tri.verts[j];
			double q;
			if (draw.info.flat || draw.info.background)
				q = 0.0; // Placed on a plane below.
			else if (draw.info.q_varies)
				q = double(v.q);
			else if (fit.valid)
				q = fit.a * double(v.z) + fit.b;
			else
				q = double(v.z) * fallback_scale;
			inv_w[i * 3 + j] = q;
			if (std::isfinite(q) && q > 0.0)
			{
				q_near = std::max(q_near, q);
				q_far = std::min(q_far, q);
			}
		}
	}
	if (q_near <= 0.0)
		q_near = 1.0;
	if (!std::isfinite(q_far) || q_far <= 0.0)
		q_far = q_near * 0.01;

	// 2D overlays carry no depth of their own. Put them on a plane just in
	// front of the nearest geometry so they keep their screen layout, and
	// backdrops on a plane just behind the farthest geometry.
	for (size_t i = 0; i < m_tris.size(); i++)
	{
		const Draw& draw = m_draws[m_tris[i].draw];
		if (draw.info.flat)
			inv_w[i * 3] = inv_w[i * 3 + 1] = inv_w[i * 3 + 2] = q_near * 1.05;
		else if (draw.info.background)
			inv_w[i * 3] = inv_w[i * 3 + 1] = inv_w[i * 3 + 2] = q_far * 0.95;
	}

	// Anything further than this is clamped. Keeps the sky in the file
	// without letting the bounding box explode.
	const double q_floor = q_near * 1e-5;

	// Estimate the horizontal FOV in two stages (closed-form from the initial
	// 60 deg unprojection, invariant to camera pitch/yaw/roll and UV rotation):
	//
	// 1) Orthogonal plane triples (Manhattan calibration): three mutually
	//    perpendicular dominant plane clusters (e.g. ground + 2 walls) give
	//    an exact, texture-independent focal length when all 3 pairs agree.
	// 2) 3D square-texel Jacobian: for textured surfaces with square texels
	//    (measured in actual texels, accounting for texture aspect ratio),
	//    ||p_u*|| == ||p_v*|| and p_u* . p_v* == 0 solve directly for k^2.
	//    Textures with low interquartile range (planar/tiled architecture)
	//    are preferred over organic meshes.
	if (auto_fov)
	{
		const double tan_half_init = std::tan(fov * 0.5 * PI / 180.0);

		// Stage 1: Orthogonal plane triples.
		struct NormalBin
		{
			u32 count = 0;
			double area = 0.0;
			double sx = 0.0, sy = 0.0, sz = 0.0;
		};
		std::unordered_map<u64, NormalBin> normal_bins;
		for (size_t i = 0; i < m_tris.size(); i++)
		{
			const StoredTri& tri = m_tris[i];
			const Draw& draw = m_draws[tri.draw];
			if (tri.culled || draw.info.flat || draw.info.background || draw.info.shadow_mask || !is_displayed(draw.info.frame_block))
				continue;

			double px[3], py[3], pz[3];
			bool ok = true;
			for (int j = 0; j < 3 && ok; j++)
			{
				const double q = inv_w[i * 3 + j];
				if (!std::isfinite(q) || q <= 0.0)
					ok = false;
				const double w = 1.0 / std::max(q, q_floor);
				px[j] = (tri.verts[j].sx - cx) * w / focal;
				py[j] = -(tri.verts[j].sy - cy) * y_scale * w / focal;
				pz[j] = -w;
			}
			if (!ok)
				continue;

			const double e1x = px[1] - px[0], e1y = py[1] - py[0], e1z = pz[1] - pz[0];
			const double e2x = px[2] - px[0], e2y = py[2] - py[0], e2z = pz[2] - pz[0];
			double nx = e1y * e2z - e1z * e2y;
			double ny = e1z * e2x - e1x * e2z;
			double nz = e1x * e2y - e1y * e2x;
			const double nl = std::sqrt(nx * nx + ny * ny + nz * nz);
			if (nl < 1e-9)
				continue;
			nx /= nl;
			ny /= nl;
			nz /= nl;
			if (ny < -0.01 || (std::fabs(ny) <= 0.01 && nz < 0.0))
			{
				nx = -nx;
				ny = -ny;
				nz = -nz;
			}
			const int bx = static_cast<int>(std::lround(nx * 16.0)) + 32;
			const int by = static_cast<int>(std::lround(ny * 16.0)) + 32;
			const int bz = static_cast<int>(std::lround(nz * 16.0)) + 32;
			const u64 key = (static_cast<u64>(bx) << 16) | (static_cast<u64>(by) << 8) | static_cast<u64>(bz);
			NormalBin& bin = normal_bins[key];
			bin.count++;
			bin.area += nl;
			bin.sx += nl * nx;
			bin.sy += nl * ny;
			bin.sz += nl * nz;
		}

		struct PlaneCluster
		{
			u32 count;
			double nx, ny, nz;
		};
		std::vector<NormalBin> sorted_bins;
		sorted_bins.reserve(normal_bins.size());
		for (const auto& [key, bin] : normal_bins)
		{
			if (bin.count >= 25)
				sorted_bins.push_back(bin);
		}
		std::sort(sorted_bins.begin(), sorted_bins.end(),
			[](const NormalBin& a, const NormalBin& b) { return a.count > b.count; });

		std::vector<PlaneCluster> clusters;
		const double merge_cos = std::cos(5.0 * PI / 180.0);
		for (const NormalBin& bin : sorted_bins)
		{
			const double l = std::sqrt(bin.sx * bin.sx + bin.sy * bin.sy + bin.sz * bin.sz);
			if (l < 1e-12)
				continue;
			const double nx = bin.sx / l, ny = bin.sy / l, nz = bin.sz / l;
			bool merged = false;
			for (PlaneCluster& c : clusters)
			{
				if (std::fabs(c.nx * nx + c.ny * ny + c.nz * nz) > merge_cos)
				{
					c.count += bin.count;
					merged = true;
					break;
				}
			}
			if (!merged)
			{
				clusters.push_back({bin.count, nx, ny, nz});
				if (clusters.size() >= 12)
					break;
			}
		}

		const auto pair_ortho_fov = [tan_half_init](const PlaneCluster& a, const PlaneCluster& b, double& out_fov) -> bool {
			const double d = std::min(1.0, std::fabs(a.nx * b.nx + a.ny * b.ny + a.nz * b.nz));
			const double ang = std::acos(d) * 180.0 / PI;
			if (ang < 55.0 || ang > 125.0)
				return false;
			const double xy_dot = a.nx * b.nx + a.ny * b.ny;
			const double z_dot = a.nz * b.nz;
			if (std::fabs(z_dot) < 0.03 || xy_dot * z_dot >= 0.0)
				return false;
			const double k = std::sqrt(-xy_dot / z_dot);
			const double est = 2.0 * std::atan(k * tan_half_init) * 180.0 / PI;
			if (est < 20.0 || est > 120.0 || !std::isfinite(est))
				return false;
			out_fov = est;
			return true;
		};

		// Stage 2: Exact 3D square-texel Jacobian. Compute this first so its
		// global median can also sanity-check 1-pair level-camera triples and
		// reject isolated stretched textures (low IQR but wrong aspect).
		std::unordered_map<u32, std::vector<double>> tex_fovs;
		std::vector<double> all_fovs;
		for (size_t i = 0; i < m_tris.size(); i++)
		{
			const StoredTri& tri = m_tris[i];
			const Draw& draw = m_draws[tri.draw];
			if (tri.culled || draw.info.flat || draw.info.background || draw.info.shadow_mask ||
				draw.texture_index == UINT32_MAX || draw.tex_width == 0 || draw.tex_height == 0 ||
				!is_displayed(draw.info.frame_block))
				continue;

			double px[3], py[3], pz[3];
			bool ok = true;
			for (int j = 0; j < 3 && ok; j++)
			{
				const double q = inv_w[i * 3 + j];
				if (!std::isfinite(q) || q <= 0.0)
					ok = false;
				const double w = 1.0 / std::max(q, q_floor);
				px[j] = (tri.verts[j].sx - cx) * w / focal;
				py[j] = -(tri.verts[j].sy - cy) * y_scale * w / focal;
				pz[j] = -w;
			}
			if (!ok)
				continue;

			const double tw = double(draw.tex_width);
			const double th = double(draw.tex_height);
			const double du[2] = {(double(tri.verts[1].u) - tri.verts[0].u) * tw, (double(tri.verts[2].u) - tri.verts[0].u) * tw};
			const double dv[2] = {(double(tri.verts[1].v) - tri.verts[0].v) * th, (double(tri.verts[2].v) - tri.verts[0].v) * th};
			const double det = du[0] * dv[1] - du[1] * dv[0];
			if (std::fabs(det) < 1e-6)
				continue;

			const double ex[2] = {px[1] - px[0], px[2] - px[0]};
			const double ey[2] = {py[1] - py[0], py[2] - py[0]};
			const double ez[2] = {pz[1] - pz[0], pz[2] - pz[0]};
			const double xu = (ex[0] * dv[1] - ex[1] * dv[0]) / det;
			const double xv = (ex[1] * du[0] - ex[0] * du[1]) / det;
			const double yu = (ey[0] * dv[1] - ey[1] * dv[0]) / det;
			const double yv = (ey[1] * du[0] - ey[0] * du[1]) / det;
			const double zu = (ez[0] * dv[1] - ez[1] * dv[0]) / det;
			const double zv = (ez[1] * du[0] - ez[0] * du[1]) / det;

			const double xy_mag = xu * xu + yu * yu + xv * xv + yv * yv;
			const double z_mag = zu * zu + zv * zv;
			if (z_mag < 0.05 * xy_mag)
				continue;

			const double a1 = (xu * xu + yu * yu) - (xv * xv + yv * yv);
			const double b1 = zv * zv - zu * zu;
			const double a2 = 2.0 * (xu * xv + yu * yv);
			const double b2 = -2.0 * zu * zv;
			const double na = std::hypot(a1, a2);
			const double nb = std::hypot(b1, b2);
			if (na < 1e-12 || nb < 1e-12)
				continue;

			const double dot_ab = a1 * b1 + a2 * b2;
			if (dot_ab / (na * nb) < 0.95)
				continue;

			const double k2 = dot_ab / (a1 * a1 + a2 * a2);
			if (!(k2 > 0.0) || !std::isfinite(k2))
				continue;

			const double est = 2.0 * std::atan(std::sqrt(k2) * tan_half_init) * 180.0 / PI;
			if (est >= 20.0 && est <= 120.0 && std::isfinite(est))
			{
				tex_fovs[draw.texture_index].push_back(est);
				all_fovs.push_back(est);
			}
		}

		double global_tex_fov = 0.0;
		const bool has_global_tex = all_fovs.size() >= 20;
		if (has_global_tex)
		{
			std::nth_element(all_fovs.begin(), all_fovs.begin() + all_fovs.size() / 2, all_fovs.end());
			global_tex_fov = all_fovs[all_fovs.size() / 2];
		}

		// Search for a mutually orthogonal triple of plane clusters.
		// Prefer triples where 2-3 pairs are well-conditioned and agree within 3 deg.
		// Also allow 1-pair triples (level camera where floor has nz ~ 0 and two
		// walls are perpendicular to the floor and to each other) if the implied FOV
		// agrees with the global 3D texture median.
		u32 best_triple_faces = 0;
		u32 best_triple_pairs = 0;
		double best_triple_fov = 0.0;
		const auto is_axis_ortho = [](const PlaneCluster& a, const PlaneCluster& b) -> bool {
			const double d = std::fabs(a.nx * b.nx + a.ny * b.ny + a.nz * b.nz);
			const double z_dot = std::fabs(a.nz * b.nz);
			return z_dot < 0.03 && d <= 0.035; // within ~2 deg of 90 deg
		};
		for (size_t i = 0; i < clusters.size(); i++)
		{
			for (size_t j = i + 1; j < clusters.size(); j++)
			{
				double fij = 0.0;
				const bool ok_ij = pair_ortho_fov(clusters[i], clusters[j], fij);
				const bool ax_ij = !ok_ij && is_axis_ortho(clusters[i], clusters[j]);
				if (!ok_ij && !ax_ij)
					continue;
				for (size_t m = j + 1; m < clusters.size(); m++)
				{
					double fim = 0.0, fjm = 0.0;
					const bool ok_im = pair_ortho_fov(clusters[i], clusters[m], fim);
					const bool ax_im = !ok_im && is_axis_ortho(clusters[i], clusters[m]);
					const bool ok_jm = pair_ortho_fov(clusters[j], clusters[m], fjm);
					const bool ax_jm = !ok_jm && is_axis_ortho(clusters[j], clusters[m]);
					if ((!ok_im && !ax_im) || (!ok_jm && !ax_jm))
						continue;

					double fs[3];
					u32 npairs = 0;
					if (ok_ij)
						fs[npairs++] = fij;
					if (ok_im)
						fs[npairs++] = fim;
					if (ok_jm)
						fs[npairs++] = fjm;
					if (npairs == 0)
						continue;

					if (npairs == 3)
					{
						if (clusters[i].count < 50 || clusters[j].count < 50 || clusters[m].count < 50)
							continue;
						std::sort(fs, fs + 3);
						if (fs[2] - fs[0] > 3.0)
							continue;
					}
					else if (npairs == 1)
					{
						// Level-camera architectural triple: one strictly horizontal floor
						// and two strictly vertical walls orthogonal to it and to each other.
						const PlaneCluster* cl[3] = {&clusters[i], &clusters[j], &clusters[m]};
						int floors = 0, walls = 0;
						for (const PlaneCluster* c : cl)
						{
							if (std::fabs(c->ny) > 0.99)
								floors++;
							else if (std::fabs(c->ny) < 0.05)
								walls++;
						}
						if (floors != 1 || walls != 2)
							continue;
						if (!has_global_tex || std::fabs(fs[0] - global_tex_fov) > 10.0)
							continue;
					}
					else
					{
						continue;
					}

					const double cand_fov = fs[npairs / 2];

					const u32 score = clusters[i].count + clusters[j].count + clusters[m].count;
					if (npairs > best_triple_pairs || (npairs == best_triple_pairs && score > best_triple_faces))
					{
						best_triple_pairs = npairs;
						best_triple_faces = score;
						best_triple_fov = cand_fov;
					}
				}
			}
		}

		if (best_triple_faces > 0)
		{
			fov = std::clamp(best_triple_fov, 20.0, 120.0);
			focal = (fb_w / 2.0) / std::tan(fov * 0.5 * PI / 180.0);
			fov_faces = best_triple_faces;
			fov_method = "orthogonal planes";
		}
		else
		{
			// Collect tightly consistent textures (low IQR), but reject isolated
			// stretched textures that have few faces or disagree wildly with the
			// global 3D texture median.
			std::vector<double> tight_fovs;
			for (auto& [texture, vals] : tex_fovs)
			{
				if (vals.size() < 40)
					continue;
				std::sort(vals.begin(), vals.end());
				const double med = vals[vals.size() / 2];
				const double iqr = vals[(vals.size() * 3) / 4] - vals[vals.size() / 4];
				if (iqr <= 3.0 && (!has_global_tex || std::fabs(med - global_tex_fov) <= 15.0))
					tight_fovs.insert(tight_fovs.end(), vals.begin(), vals.end());
			}

			if (tight_fovs.size() >= 100 && (!has_global_tex || tight_fovs.size() * 10 >= all_fovs.size()))
			{
				std::nth_element(tight_fovs.begin(), tight_fovs.begin() + tight_fovs.size() / 2, tight_fovs.end());
				fov = std::clamp(tight_fovs[tight_fovs.size() / 2], 20.0, 120.0);
				focal = (fb_w / 2.0) / std::tan(fov * 0.5 * PI / 180.0);
				fov_faces = static_cast<u32>(tight_fovs.size());
				fov_method = "consistent 3D textures";
			}
			else if (has_global_tex)
			{
				fov = std::clamp(global_tex_fov, 20.0, 120.0);
				focal = (fb_w / 2.0) / std::tan(fov * 0.5 * PI / 180.0);
				fov_faces = static_cast<u32>(all_fovs.size());
				fov_method = "3D textures";
			}
		}
	}

	// Second pass: unproject and weld.
	std::unordered_map<VertexKey, u32, KeyHash<VertexKey>> position_map;
	std::unordered_map<UVKey, u32, KeyHash<UVKey>> uv_map;
	scene.faces.reserve(m_tris.size());
	scene.positions.reserve(m_tris.size());
	scene.uvs.reserve(m_tris.size());

	std::vector<double> depth_samples;
	depth_samples.reserve(m_tris.size());

	u32 unresolved = 0;
	for (size_t i = 0; i < m_tris.size(); i++)
	{
		const StoredTri& tri = m_tris[i];
		const Draw& draw = m_draws[tri.draw];

		if (GSConfig.Screenshot3DExcludeShadow && draw.info.shadow_mask)
			continue;
		if (GSConfig.Screenshot3DExcludeFlat && draw.info.flat)
			continue;

		ResolvedFace face;
		face.draw = tri.draw;
		face.culled = tri.culled;

		bool ok = true;
		ResolvedVert resolved[3];
		const bool is_main_3d = !draw.info.flat && !draw.info.background && !draw.info.shadow_mask &&
			is_displayed(draw.info.frame_block);
		for (int j = 0; j < 3 && ok; j++)
		{
			const Vert& v = tri.verts[j];
			double q = inv_w[i * 3 + j];
			if (!std::isfinite(q) || (draw.info.q_varies && !draw.info.background && q <= 0.0))
			{
				// Behind the camera: cannot be unprojected.
				ok = false;
				break;
			}
			q = std::max(q, q_floor);
			const double w = 1.0 / q;

			ResolvedVert& r = resolved[j];
			r.x = static_cast<float>((v.sx - cx) * w / focal);
			r.y = static_cast<float>(-(v.sy - cy) * y_scale * w / focal);
			r.z = static_cast<float>(-w);
			r.u = v.u;
			r.v = v.v; // Raw PS2 top-left UV (matches glTF; flipped to 1-v for OBJ)
			switch (draw.info.color_mode)
			{
				case ColorMode::Vertex:
					r.r = v.r / 255.0f;
					r.g = v.g / 255.0f;
					r.b = v.b / 255.0f;
					break;
				case ColorMode::Modulate:
					r.r = std::min(v.r / 128.0f, 1.0f);
					r.g = std::min(v.g / 128.0f, 1.0f);
					r.b = std::min(v.b / 128.0f, 1.0f);
					break;
				case ColorMode::Decal:
					r.r = r.g = r.b = 1.0f;
					break;
			}
			r.a = draw.info.alpha_blend ? std::min(v.a / 128.0f, 1.0f) : 1.0f;
			if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z))
				ok = false;
			else if (is_main_3d && !tri.culled && j == 0)
				depth_samples.push_back(w);
		}
		if (!ok)
		{
			unresolved++;
			continue;
		}

		for (int j = 0; j < 3; j++)
		{
			const ResolvedVert& r = resolved[j];
			const VertexKey vkey{{FloatBits(r.x), FloatBits(r.y), FloatBits(r.z),
				FloatBits(r.r), FloatBits(r.g), FloatBits(r.b), FloatBits(r.a)}};
			auto [vit, vinserted] = position_map.try_emplace(vkey, static_cast<u32>(scene.positions.size()));
			if (vinserted)
				scene.positions.push_back(r);
			face.v[j] = vit->second;

			const UVKey tkey{{FloatBits(r.u), FloatBits(r.v)}};
			auto [tit, tinserted] = uv_map.try_emplace(tkey, static_cast<u32>(scene.uvs.size()));
			if (tinserted)
				scene.uvs.emplace_back(r.u, r.v);
			face.vt[j] = tit->second;
		}
		scene.faces.push_back(face);
	}
	m_stats.dropped += unresolved;

	// Normalize world scale so the median 3D depth is 10.0 meters.
	double world_scale = 1.0;
	if (GSConfig.Screenshot3DNormalizeScale && !depth_samples.empty())
	{
		std::nth_element(depth_samples.begin(), depth_samples.begin() + depth_samples.size() / 2, depth_samples.end());
		const double w_med = depth_samples[depth_samples.size() / 2];
		if (w_med > 1e-6 && std::isfinite(w_med))
		{
			world_scale = 10.0 / w_med;
			for (ResolvedVert& r : scene.positions)
			{
				r.x = static_cast<float>(double(r.x) * world_scale);
				r.y = static_cast<float>(double(r.y) * world_scale);
				r.z = static_cast<float>(double(r.z) * world_scale);
			}
		}
	}

	// Optional horizon leveling: align the dominant floor normal to +Y and
	// rotate the exported camera by the exact same quaternion so Camera View
	// stays identical while the stage sits flat on the ground grid.
	if (GSConfig.Screenshot3DLevelHorizon && !scene.faces.empty())
	{
		struct FloorBin
		{
			u32 count = 0;
			double sx = 0.0, sy = 0.0, sz = 0.0;
		};
		std::unordered_map<u64, FloorBin> floor_bins;
		for (const ResolvedFace& f : scene.faces)
		{
			const Draw& draw = m_draws[f.draw];
			if (f.culled || draw.info.flat || draw.info.background || draw.info.shadow_mask ||
				!is_displayed(draw.info.frame_block))
				continue;
			const ResolvedVert& p0 = scene.positions[f.v[0]];
			const ResolvedVert& p1 = scene.positions[f.v[1]];
			const ResolvedVert& p2 = scene.positions[f.v[2]];
			const double e1x = double(p1.x) - p0.x, e1y = double(p1.y) - p0.y, e1z = double(p1.z) - p0.z;
			const double e2x = double(p2.x) - p0.x, e2y = double(p2.y) - p0.y, e2z = double(p2.z) - p0.z;
			double nx = e1y * e2z - e1z * e2y;
			double ny = e1z * e2x - e1x * e2z;
			double nz = e1x * e2y - e1y * e2x;
			const double nl = std::sqrt(nx * nx + ny * ny + nz * nz);
			if (nl < 1e-9)
				continue;
			nx /= nl;
			ny /= nl;
			nz /= nl;
			if (ny < 0.0)
			{
				nx = -nx;
				ny = -ny;
				nz = -nz;
			}
			if (ny < 0.7)
				continue;
			const int bx = static_cast<int>(std::lround(nx * 16.0)) + 32;
			const int by = static_cast<int>(std::lround(ny * 16.0)) + 32;
			const int bz = static_cast<int>(std::lround(nz * 16.0)) + 32;
			const u64 key = (static_cast<u64>(bx) << 16) | (static_cast<u64>(by) << 8) | static_cast<u64>(bz);
			FloorBin& b = floor_bins[key];
			b.count++;
			b.sx += nl * nx;
			b.sy += nl * ny;
			b.sz += nl * nz;
		}
		u32 best_cnt = 0;
		double fnx = 0.0, fny = 1.0, fnz = 0.0;
		for (const auto& [k, b] : floor_bins)
		{
			if (b.count >= 30 && b.count > best_cnt)
			{
				const double l = std::sqrt(b.sx * b.sx + b.sy * b.sy + b.sz * b.sz);
				if (l > 1e-12)
				{
					best_cnt = b.count;
					fnx = b.sx / l;
					fny = b.sy / l;
					fnz = b.sz / l;
				}
			}
		}
		if (best_cnt > 0 && fny < std::cos(0.5 * PI / 180.0))
		{
			// Minimal quaternion rotating (fnx, fny, fnz) -> (0, 1, 0):
			// axis = n x (0,1,0) = (-fnz, 0, fnx)
			const double ax = -fnz, ay = 0.0, az = fnx;
			const double sin_a = std::hypot(ax, az);
			const double angle = std::atan2(sin_a, fny);
			if (sin_a > 1e-9 && angle < 45.0 * PI / 180.0)
			{
				const double ux = ax / sin_a, uy = ay / sin_a, uz = az / sin_a;
				const double half = angle * 0.5;
				const double s = std::sin(half), c = std::cos(half);
				const double qx = ux * s, qy = uy * s, qz = uz * s, qw = c;
				// Rotation matrix from unit quaternion (qx, qy, qz, qw)
				const double m00 = 1.0 - 2.0 * (qy * qy + qz * qz);
				const double m01 = 2.0 * (qx * qy - qz * qw);
				const double m02 = 2.0 * (qx * qz + qy * qw);
				const double m10 = 2.0 * (qx * qy + qz * qw);
				const double m11 = 1.0 - 2.0 * (qx * qx + qz * qz);
				const double m12 = 2.0 * (qy * qz - qx * qw);
				const double m20 = 2.0 * (qx * qz - qy * qw);
				const double m21 = 2.0 * (qy * qz + qx * qw);
				const double m22 = 1.0 - 2.0 * (qx * qx + qy * qy);
				for (ResolvedVert& r : scene.positions)
				{
					const double x = r.x, y = r.y, z = r.z;
					r.x = static_cast<float>(m00 * x + m01 * y + m02 * z);
					r.y = static_cast<float>(m10 * x + m11 * y + m12 * z);
					r.z = static_cast<float>(m20 * x + m21 * y + m22 * z);
				}
				scene.cam_quat[0] = static_cast<float>(qx);
				scene.cam_quat[1] = static_cast<float>(qy);
				scene.cam_quat[2] = static_cast<float>(qz);
				scene.cam_quat[3] = static_cast<float>(qw);
				scene.horizon_leveled = true;
			}
		}
	}

	// Compute camera clip distances from normalized depths.
	double min_d = std::numeric_limits<double>::infinity();
	double max_d = 0.0;
	for (const double w : depth_samples)
	{
		const double d = w * world_scale;
		if (d > 0.0 && std::isfinite(d))
		{
			min_d = std::min(min_d, d);
			max_d = std::max(max_d, d);
		}
	}
	scene.z_near = std::isfinite(min_d) ? static_cast<float>(std::max(0.01, min_d * 0.25)) : 0.05f;
	scene.z_far = max_d > 0.0 ? static_cast<float>(std::max(100.0, max_d * 4.0)) : 1000.0f;

	scene.fb_w = fb_w;
	scene.fb_h = fb_h;
	scene.cx = cx;
	scene.cy = cy;
	scene.display_aspect = display_aspect;
	scene.y_scale = y_scale;
	scene.fov = fov;
	scene.focal = focal;
	scene.fov_faces = fov_faces;
	scene.fov_method = fov_method;
	scene.world_scale = world_scale;
	scene.z_max = z_max;
	return scene;
}

bool GS3DScreenshot::DumpOBJ(const std::string& filename, const DepthFit& fit, const SceneExportData& scene) const
{
	const std::string path = Path::Combine(m_dump_dir, filename + ".obj");
	auto file = FileSystem::OpenManagedCFile(path.c_str(), "wb");
	if (!file)
		return false;
	std::FILE* fp = file.get();

	const bool auto_fov = GSConfig.Screenshot3DFOV <= 0.0f;
	u32 q_draws = 0, flat_draws = 0, bg_draws = 0, shadow_draws = 0;
	for (const Draw& draw : m_draws)
	{
		q_draws += draw.info.q_varies ? 1 : 0;
		flat_draws += draw.info.flat ? 1 : 0;
		bg_draws += draw.info.background ? 1 : 0;
		shadow_draws += draw.info.shadow_mask ? 1 : 0;
	}

	WriteText(fp, "# PCSX2 3D Screenshot\n");
	WriteText(fp, "# Right-handed view space: +X right, +Y up, camera looks down -Z.\n");
	WriteText(fp, "# framebuffer {}x{} pixels (center {:.1f},{:.1f}), display aspect {:.4f} (pixel aspect {:.4f}, vertical scale {:.4f})\n",
		scene.fb_w, scene.fb_h, scene.cx, scene.cy, scene.display_aspect, 1.0 / scene.y_scale, scene.y_scale);
	if (scene.fov_faces > 0)
		WriteText(fp, "# horizontal fov {:.1f} deg (focal length {:.2f} px), estimated from {} faces ({}); set Screenshot3DFOV in PCSX2.ini [EmuCore/GS] to override\n",
			scene.fov, scene.focal, scene.fov_faces, scene.fov_method);
	else if (auto_fov)
		WriteText(fp, "# horizontal fov {:.1f} deg (focal length {:.2f} px), default: no calibration cues found; set Screenshot3DFOV in PCSX2.ini [EmuCore/GS] if proportions look off\n", scene.fov, scene.focal);
	else
		WriteText(fp, "# horizontal fov {:.1f} deg (focal length {:.2f} px) from Screenshot3DFOV; set it to 0 for automatic estimation\n", scene.fov, scene.focal);
	if (scene.world_scale != 1.0 || scene.horizon_leveled)
		WriteText(fp, "# transform: world_scale {:.6g}, horizon_leveled {}\n", scene.world_scale, scene.horizon_leveled ? "yes" : "no");
	WriteText(fp, "# depth: {} draws with per-vertex Q (used as 1/w), {} flat 2D draws, {} shadow/mask draws, {} draws total\n",
		q_draws, flat_draws, shadow_draws, static_cast<u32>(m_draws.size()));
	if (fit.valid)
		WriteText(fp, "# depth buffer fit: 1/w = {:.6e} * z + {:.6e} (from {} draws, {:.0f}% of {} vertices within 10%), used for draws without Q\n",
			fit.a, fit.b, fit.draws, fit.inlier_fraction * 100.0, fit.samples);
	else if (fit.draws > 0)
		WriteText(fp, "# depth buffer fit rejected (only {:.0f}% of {} vertices agree); draws without Q use 1/w = z / {}\n",
			fit.inlier_fraction * 100.0, fit.samples, scene.z_max);
	else if (scene.z_max > 0)
		WriteText(fp, "# no draws with usable per-vertex Q; draws without Q use 1/w = z / {}\n", scene.z_max);
	else
		WriteText(fp, "# no 3D draws in this frame\n");
	WriteText(fp, "# flat 2D draws are placed on a plane just in front of the nearest geometry; {} backdrop draws (Q and Z inconsistent) on a plane behind the farthest\n", bg_draws);
	WriteText(fp, "# objects: d<draw> = draw call, _rt = offscreen render target, _flat = 2D overlay, _bg = backdrop, _wide = spans >3 screens, _shadow = shadow/mask draw; groups Normal/Culled\n");
	WriteText(fp, "# {} faces, {} vertices, {} triangles dropped (NaN, degenerate or behind the camera), {} texture export failures\n",
		scene.faces.size(), scene.positions.size(), m_stats.dropped, m_stats.texture_failures);
	WriteText(fp, "mtllib {}.mtl\n\n", filename);

	// v - Vertex position and color
	for (const ResolvedVert& r : scene.positions)
		WriteText(fp, "v {} {} {} {:.4f} {:.4f} {:.4f}\n", r.x, r.y, r.z, r.r, r.g, r.b);
	WriteText(fp, "\n");

	// vt - Texture coordinates (OBJ uses bottom-left origin: 1 - v)
	for (const auto& uv : scene.uvs)
		WriteText(fp, "vt {} {}\n", uv.first, 1.0f - uv.second);
	WriteText(fp, "\n");

	u32 last_draw = UINT32_MAX;
	bool last_culled = false;
	for (const ResolvedFace& face : scene.faces)
	{
		if (face.draw != last_draw)
		{
			const Draw& draw = m_draws[face.draw];
			const bool offscreen = !m_display_blocks.empty() &&
				std::find(m_display_blocks.begin(), m_display_blocks.end(), draw.info.frame_block) == m_display_blocks.end();
			const bool wide = (draw.sx_max - draw.sx_min) > 3.0f * scene.fb_w || (draw.sy_max - draw.sy_min) > 3.0f * scene.fb_h;
			WriteText(fp, "o d{:04}{}{}{}{}{}\n", face.draw, offscreen ? "_rt" : "", draw.info.flat ? "_flat" : "",
				draw.info.background ? "_bg" : "", wide && !draw.info.background ? "_wide" : "",
				draw.info.shadow_mask ? "_shadow" : "");
			if (draw.texture_index == UINT32_MAX)
				WriteText(fp, "usemtl NoTexture\n");
			else
				WriteText(fp, "usemtl {}\n", m_textures[draw.texture_index]);
			WriteText(fp, "g {}\n", face.culled ? "Culled" : "Normal");
			last_draw = face.draw;
			last_culled = face.culled;
		}
		else if (face.culled != last_culled)
		{
			WriteText(fp, "g {}\n", face.culled ? "Culled" : "Normal");
			last_culled = face.culled;
		}

		// Winding is flipped relative to the GS vertex order to compensate
		// for the Y flip.
		WriteText(fp, "f {}/{} {}/{} {}/{}\n",
			face.v[0] + 1, face.vt[0] + 1,
			face.v[2] + 1, face.vt[2] + 1,
			face.v[1] + 1, face.vt[1] + 1);
	}

	const bool write_ok = std::ferror(fp) == 0;
	return std::fclose(file.release()) == 0 && write_ok;
}

bool GS3DScreenshot::DumpMTL(const std::string& filename) const
{
	const std::string path = Path::Combine(m_dump_dir, filename + ".mtl");
	auto file = FileSystem::OpenManagedCFile(path.c_str(), "wb");
	if (!file)
		return false;
	std::FILE* fp = file.get();

	WriteText(fp, "newmtl NoTexture\n");
	WriteText(fp, "Kd 1 1 1\n\n");

	for (const auto& texture : m_textures)
	{
		WriteText(fp, "newmtl {}\n", texture);
		WriteText(fp, "Kd 1 1 1\n");
		WriteText(fp, "map_Kd {}\n", texture);
		// Textures are RGBA PNGs; expose the alpha channel as well.
		WriteText(fp, "map_d {}\n\n", texture);
	}

	const bool write_ok = std::ferror(fp) == 0;
	return std::fclose(file.release()) == 0 && write_ok;
}

bool GS3DScreenshot::DumpGLB(const std::string& filename, const SceneExportData& scene) const
{
	const std::string path = Path::Combine(m_dump_dir, filename + ".glb");
	auto file = FileSystem::OpenManagedCFile(path.c_str(), "wb");
	if (!file)
		return false;

	constexpr double PI = 3.14159265358979323846;

	// Group faces by draw index (preserving draw order).
	std::unordered_map<u32, std::vector<u32>> draw_faces;
	std::vector<u32> draw_order;
	for (size_t i = 0; i < scene.faces.size(); i++)
	{
		const u32 d = scene.faces[i].draw;
		auto [it, inserted] = draw_faces.try_emplace(d);
		if (inserted)
			draw_order.push_back(d);
		it->second.push_back(static_cast<u32>(i));
	}

	std::vector<u8> bin;
	bin.reserve(scene.positions.size() * 32 + scene.faces.size() * 12);

	struct BufferViewDef
	{
		u32 byte_offset;
		u32 byte_length;
		u32 target; // 0 = none (image), 34962 = ARRAY_BUFFER, 34963 = ELEMENT_ARRAY_BUFFER
	};
	struct AccessorDef
	{
		u32 buffer_view;
		u32 component_type;
		u32 count;
		const char* type;
		bool normalized = false;
		bool has_minmax = false;
		float min_v[3] = {0, 0, 0};
		float max_v[3] = {0, 0, 0};
	};
	struct ImageDef
	{
		u32 buffer_view;
		std::string name;
	};
	struct TextureDef
	{
		u32 sampler;
		u32 source;
	};
	struct MaterialDef
	{
		std::string name;
		u32 tex_gltf_index = UINT32_MAX;
		const char* alpha_mode = "OPAQUE";
		float alpha_cutoff = 0.1f;
	};
	struct MeshDef
	{
		std::string name;
		u32 pos_acc;
		u32 uv_acc;
		u32 col_acc;
		u32 idx_acc;
		u32 mat_index;
	};

	std::vector<BufferViewDef> buffer_views;
	std::vector<AccessorDef> accessors;
	std::vector<ImageDef> images;
	std::vector<TextureDef> gltf_textures;
	std::vector<MaterialDef> materials;
	std::vector<MeshDef> meshes;

	// Map m_textures index -> glTF image index, and (image, sampler) -> glTF texture index.
	std::vector<u32> tex_to_image(m_textures.size(), UINT32_MAX);
	std::unordered_map<u64, u32> tex_sampler_map;
	const auto get_gltf_texture = [&](u32 tex_idx, bool clamp_u, bool clamp_v) -> u32 {
		if (tex_idx >= m_textures.size())
			return UINT32_MAX;
		u32 img_idx = tex_to_image[tex_idx];
		if (img_idx == UINT32_MAX)
		{
			const std::vector<u8>* png_ptr = &m_texture_pngs[tex_idx];
			std::vector<u8> disk_png;
			if (png_ptr->empty())
			{
				auto read = FileSystem::ReadBinaryFile(Path::Combine(m_dump_dir, m_textures[tex_idx]).c_str());
				if (!read || read->empty())
					return UINT32_MAX;
				disk_png = std::move(*read);
				png_ptr = &disk_png;
			}
			const u32 bv_idx = static_cast<u32>(buffer_views.size());
			const u32 offset = AppendBinAligned(bin, png_ptr->data(), png_ptr->size());
			buffer_views.push_back({offset, static_cast<u32>(png_ptr->size()), 0});
			img_idx = static_cast<u32>(images.size());
			images.push_back({bv_idx, m_textures[tex_idx]});
			tex_to_image[tex_idx] = img_idx;
		}
		const u32 sampler_idx = (clamp_u ? 1u : 0u) | (clamp_v ? 2u : 0u);
		const u64 key = (static_cast<u64>(img_idx) << 2) | sampler_idx;
		auto [it, inserted] = tex_sampler_map.try_emplace(key, static_cast<u32>(gltf_textures.size()));
		if (inserted)
			gltf_textures.push_back({sampler_idx, img_idx});
		return it->second;
	};

	// Deduplicate materials by (gltf_tex_index, alpha_mode_id, cutoff_u8).
	std::unordered_map<u64, u32> mat_map;
	const auto get_material = [&](const Draw& draw) -> u32 {
		const u32 gltf_tex = (draw.texture_index != UINT32_MAX)
			? get_gltf_texture(draw.texture_index, draw.info.clamp_u, draw.info.clamp_v)
			: UINT32_MAX;
		const bool tex_has_alpha = (draw.texture_index < m_texture_has_alpha.size()) && m_texture_has_alpha[draw.texture_index];
		const bool vert_has_alpha = draw.info.alpha_blend && draw.a_min < 126;
		u8 mode_id = 0; // 0 = OPAQUE, 1 = MASK, 2 = BLEND
		float cutoff = 0.1f;
		if (draw.info.alpha_blend && (tex_has_alpha || vert_has_alpha))
		{
			mode_id = 2;
		}
		else if (gltf_tex != UINT32_MAX && (draw.info.alpha_test || tex_has_alpha))
		{
			mode_id = 1;
			cutoff = draw.info.alpha_test ? std::clamp(draw.info.alpha_ref / 128.0f, 0.01f, 0.99f) : 0.1f;
		}
		const u8 cutoff_u8 = static_cast<u8>(std::lround(cutoff * 255.0f));
		const u64 key = (static_cast<u64>(gltf_tex) << 16) | (static_cast<u64>(mode_id) << 8) | cutoff_u8;
		auto [it, inserted] = mat_map.try_emplace(key, static_cast<u32>(materials.size()));
		if (inserted)
		{
			MaterialDef mat;
			mat.tex_gltf_index = gltf_tex;
			mat.alpha_mode = mode_id == 2 ? "BLEND" : (mode_id == 1 ? "MASK" : "OPAQUE");
			mat.alpha_cutoff = cutoff;
			mat.name = (gltf_tex != UINT32_MAX) ? images[gltf_textures[gltf_tex].source].name : "NoTexture";
			if (mode_id == 2)
				mat.name += "_blend";
			else if (mode_id == 1)
				mat.name += "_mask";
			materials.push_back(std::move(mat));
		}
		return it->second;
	};

	// Category child lists for clean scene hierarchy in Blender Outliner.
	std::vector<u32> cat_3d, cat_wide, cat_bg, cat_flat, cat_rt, cat_shadow;
	struct NodeDef
	{
		std::string name;
		u32 mesh_index = UINT32_MAX;
		u32 camera_index = UINT32_MAX;
		bool has_rotation = false;
		float rotation[4] = {0, 0, 0, 1};
		std::vector<u32> children;
	};
	std::vector<NodeDef> nodes;

	// Build one mesh + node per draw call.
	struct PairKey
	{
		u32 v, vt;
		bool operator==(const PairKey& o) const { return v == o.v && vt == o.vt; }
	};
	struct PairHash
	{
		size_t operator()(const PairKey& k) const { return (static_cast<size_t>(k.v) * 2654435761u) ^ k.vt; }
	};

	const auto to_u8 = [](float x) -> u8 {
		return static_cast<u8>(std::clamp(std::lround(x * 255.0f), 0l, 255l));
	};
	// glTF 2.0 COLOR_0 is linear, while PS2 vertex colors are sRGB (~gamma 2.2).
	const auto srgb_to_linear_u8 = [](float x) -> u8 {
		const float c = std::clamp(x, 0.0f, 1.0f);
		const float lin = (c <= 0.04045f) ? (c / 12.92f) : std::pow((c + 0.055f) / 1.055f, 2.4f);
		return static_cast<u8>(std::clamp(std::lround(lin * 255.0f), 0l, 255l));
	};

	for (const u32 d : draw_order)
	{
		const Draw& draw = m_draws[d];
		const auto& face_indices = draw_faces[d];
		if (face_indices.empty())
			continue;

		std::vector<float> pos_buf;
		std::vector<float> uv_buf;
		std::vector<u8> col_buf;
		std::vector<u32> idx_buf;
		pos_buf.reserve(face_indices.size() * 9);
		uv_buf.reserve(face_indices.size() * 6);
		col_buf.reserve(face_indices.size() * 12);
		idx_buf.reserve(face_indices.size() * 3);

		std::unordered_map<PairKey, u32, PairHash> local_map;
		float min_p[3] = {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()};
		float max_p[3] = {-std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};

		for (const u32 fi : face_indices)
		{
			const ResolvedFace& f = scene.faces[fi];
			// Same winding flip (0, 2, 1) as OBJ to compensate for Y flip.
			const int order[3] = {0, 2, 1};
			for (int k = 0; k < 3; k++)
			{
				const int j = order[k];
				const PairKey pk{f.v[j], f.vt[j]};
				auto [it, inserted] = local_map.try_emplace(pk, static_cast<u32>(pos_buf.size() / 3));
				if (inserted)
				{
					const ResolvedVert& rv = scene.positions[f.v[j]];
					const auto& uv = scene.uvs[f.vt[j]];
					pos_buf.push_back(rv.x);
					pos_buf.push_back(rv.y);
					pos_buf.push_back(rv.z);
					min_p[0] = std::min(min_p[0], rv.x);
					min_p[1] = std::min(min_p[1], rv.y);
					min_p[2] = std::min(min_p[2], rv.z);
					max_p[0] = std::max(max_p[0], rv.x);
					max_p[1] = std::max(max_p[1], rv.y);
					max_p[2] = std::max(max_p[2], rv.z);

					uv_buf.push_back(uv.first);
					uv_buf.push_back(uv.second); // glTF top-left UV matches PS2 directly

					col_buf.push_back(srgb_to_linear_u8(rv.r));
					col_buf.push_back(srgb_to_linear_u8(rv.g));
					col_buf.push_back(srgb_to_linear_u8(rv.b));
					col_buf.push_back(to_u8(rv.a));
				}
				idx_buf.push_back(it->second);
			}
		}

		const u32 vcount = static_cast<u32>(pos_buf.size() / 3);
		if (vcount == 0 || idx_buf.empty())
			continue;

		const u32 pos_bv = static_cast<u32>(buffer_views.size());
		buffer_views.push_back({AppendBinAligned(bin, pos_buf.data(), pos_buf.size() * sizeof(float)),
			static_cast<u32>(pos_buf.size() * sizeof(float)), 34962});
		const u32 uv_bv = static_cast<u32>(buffer_views.size());
		buffer_views.push_back({AppendBinAligned(bin, uv_buf.data(), uv_buf.size() * sizeof(float)),
			static_cast<u32>(uv_buf.size() * sizeof(float)), 34962});
		const u32 col_bv = static_cast<u32>(buffer_views.size());
		buffer_views.push_back({AppendBinAligned(bin, col_buf.data(), col_buf.size()),
			static_cast<u32>(col_buf.size()), 34962});
		const u32 idx_bv = static_cast<u32>(buffer_views.size());
		buffer_views.push_back({AppendBinAligned(bin, idx_buf.data(), idx_buf.size() * sizeof(u32)),
			static_cast<u32>(idx_buf.size() * sizeof(u32)), 34963});

		const u32 pos_acc = static_cast<u32>(accessors.size());
		AccessorDef p_acc{pos_bv, 5126, vcount, "VEC3", false, true};
		std::memcpy(p_acc.min_v, min_p, sizeof(min_p));
		std::memcpy(p_acc.max_v, max_p, sizeof(max_p));
		accessors.push_back(p_acc);

		const u32 uv_acc = static_cast<u32>(accessors.size());
		accessors.push_back({uv_bv, 5126, vcount, "VEC2", false, false});

		const u32 col_acc = static_cast<u32>(accessors.size());
		accessors.push_back({col_bv, 5121, vcount, "VEC4", true, false});

		const u32 idx_acc = static_cast<u32>(accessors.size());
		accessors.push_back({idx_bv, 5125, static_cast<u32>(idx_buf.size()), "SCALAR", false, false});

		const bool offscreen = !m_display_blocks.empty() &&
			std::find(m_display_blocks.begin(), m_display_blocks.end(), draw.info.frame_block) == m_display_blocks.end();
		const bool wide = (draw.sx_max - draw.sx_min) > 3.0f * scene.fb_w || (draw.sy_max - draw.sy_min) > 3.0f * scene.fb_h;
		std::string name = fmt::format("d{:04}{}{}{}{}{}", d, offscreen ? "_rt" : "", draw.info.flat ? "_flat" : "",
			draw.info.background ? "_bg" : "", wide && !draw.info.background ? "_wide" : "",
			draw.info.shadow_mask ? "_shadow" : "");

		const u32 mesh_idx = static_cast<u32>(meshes.size());
		meshes.push_back({name, pos_acc, uv_acc, col_acc, idx_acc, get_material(draw)});

		const u32 node_idx = static_cast<u32>(nodes.size());
		NodeDef nd;
		nd.name = std::move(name);
		nd.mesh_index = mesh_idx;
		nodes.push_back(std::move(nd));

		if (draw.info.shadow_mask)
			cat_shadow.push_back(node_idx);
		else if (offscreen)
			cat_rt.push_back(node_idx);
		else if (draw.info.flat)
			cat_flat.push_back(node_idx);
		else if (draw.info.background)
			cat_bg.push_back(node_idx);
		else if (wide)
			cat_wide.push_back(node_idx);
		else
			cat_3d.push_back(node_idx);
	}

	// Build root nodes: CaptureCam + category groups.
	std::vector<u32> root_nodes;
	{
		const u32 cam_node_idx = static_cast<u32>(nodes.size());
		NodeDef cam_node;
		cam_node.name = "CaptureCam";
		cam_node.camera_index = 0;
		if (scene.horizon_leveled)
		{
			cam_node.has_rotation = true;
			std::memcpy(cam_node.rotation, scene.cam_quat, sizeof(scene.cam_quat));
		}
		nodes.push_back(std::move(cam_node));
		root_nodes.push_back(cam_node_idx);
	}
	const auto add_group = [&](const char* group_name, std::vector<u32>& children) {
		if (children.empty())
			return;
		const u32 g_idx = static_cast<u32>(nodes.size());
		NodeDef g;
		g.name = group_name;
		g.children = std::move(children);
		nodes.push_back(std::move(g));
		root_nodes.push_back(g_idx);
	};
	add_group("Scene_3D", cat_3d);
	add_group("Wide_Environment", cat_wide);
	add_group("Backdrops_BG", cat_bg);
	add_group("Overlays_Flat", cat_flat);
	add_group("Offscreen_RT", cat_rt);
	add_group("Shadow_Volumes", cat_shadow);

	// Pad BIN chunk to 4-byte boundary.
	while ((bin.size() & 3u) != 0)
		bin.push_back(0);

	// Compute vertical FOV (radians) for glTF perspective camera.
	const double yfov = 2.0 * std::atan(std::tan(scene.fov * 0.5 * PI / 180.0) / scene.display_aspect);

	// Serialize JSON chunk.
	std::string json;
	json.reserve(65536);
	json += "{\"asset\":{\"version\":\"2.0\",\"generator\":\"PCSX2 3D Ripper\"},";
	json += "\"extensionsUsed\":[\"KHR_materials_unlit\"],";
	json += "\"scene\":0,\"scenes\":[{\"name\":\"PCSX2_Capture\",\"nodes\":[";
	for (size_t i = 0; i < root_nodes.size(); i++)
		json += fmt::format("{}{}", i > 0 ? "," : "", root_nodes[i]);
	json += "]}],";

	// Cameras
	json += fmt::format("\"cameras\":[{{\"name\":\"CaptureCam\",\"type\":\"perspective\",\"perspective\":{{\"aspectRatio\":{:.6g},\"yfov\":{:.6g},\"znear\":{:.6g},\"zfar\":{:.6g}}}}}],",
		scene.display_aspect, yfov, scene.z_near, scene.z_far);

	// Nodes
	json += "\"nodes\":[";
	for (size_t i = 0; i < nodes.size(); i++)
	{
		const NodeDef& nd = nodes[i];
		if (i > 0)
			json += ",";
		json += fmt::format("{{\"name\":\"{}\"", JsonEscape(nd.name));
		if (nd.mesh_index != UINT32_MAX)
			json += fmt::format(",\"mesh\":{}", nd.mesh_index);
		if (nd.camera_index != UINT32_MAX)
			json += fmt::format(",\"camera\":{}", nd.camera_index);
		if (nd.has_rotation)
			json += fmt::format(",\"rotation\":[{:.7g},{:.7g},{:.7g},{:.7g}]",
				nd.rotation[0], nd.rotation[1], nd.rotation[2], nd.rotation[3]);
		if (!nd.children.empty())
		{
			json += ",\"children\":[";
			for (size_t c = 0; c < nd.children.size(); c++)
				json += fmt::format("{}{}", c > 0 ? "," : "", nd.children[c]);
			json += "]";
		}
		json += "}";
	}
	json += "]";

	// Meshes
	if (!meshes.empty())
	{
		json += ",\"meshes\":[";
		for (size_t i = 0; i < meshes.size(); i++)
		{
			const MeshDef& m = meshes[i];
			if (i > 0)
				json += ",";
			json += fmt::format("{{\"name\":\"{}\",\"primitives\":[{{\"attributes\":{{\"POSITION\":{},\"TEXCOORD_0\":{},\"COLOR_0\":{}}},\"indices\":{},\"material\":{}}}]}}",
				JsonEscape(m.name), m.pos_acc, m.uv_acc, m.col_acc, m.idx_acc, m.mat_index);
		}
		json += "]";
	}

	// Materials
	if (!materials.empty())
	{
		json += ",\"materials\":[";
		for (size_t i = 0; i < materials.size(); i++)
		{
			const MaterialDef& m = materials[i];
			if (i > 0)
				json += ",";
			json += fmt::format("{{\"name\":\"{}\",\"pbrMetallicRoughness\":{{\"baseColorFactor\":[1,1,1,1]", JsonEscape(m.name));
			if (m.tex_gltf_index != UINT32_MAX)
				json += fmt::format(",\"baseColorTexture\":{{\"index\":{}}}", m.tex_gltf_index);
			json += ",\"metallicFactor\":0,\"roughnessFactor\":1}";
			if (std::strcmp(m.alpha_mode, "OPAQUE") != 0)
			{
				json += fmt::format(",\"alphaMode\":\"{}\"", m.alpha_mode);
				if (std::strcmp(m.alpha_mode, "MASK") == 0)
					json += fmt::format(",\"alphaCutoff\":{:.4g}", m.alpha_cutoff);
			}
			json += ",\"doubleSided\":true,\"extensions\":{\"KHR_materials_unlit\":{}}}";
		}
		json += "]";
	}

	// Samplers (0: R/R, 1: C/R, 2: R/C, 3: C/C), Textures, Images
	if (!images.empty())
	{
		json += ",\"samplers\":["
				"{\"magFilter\":9728,\"minFilter\":9729,\"wrapS\":10497,\"wrapT\":10497},"
				"{\"magFilter\":9728,\"minFilter\":9729,\"wrapS\":33071,\"wrapT\":10497},"
				"{\"magFilter\":9728,\"minFilter\":9729,\"wrapS\":10497,\"wrapT\":33071},"
				"{\"magFilter\":9728,\"minFilter\":9729,\"wrapS\":33071,\"wrapT\":33071}]";
		json += ",\"textures\":[";
		for (size_t i = 0; i < gltf_textures.size(); i++)
			json += fmt::format("{}{{\"sampler\":{},\"source\":{}}}",
				i > 0 ? "," : "", gltf_textures[i].sampler, gltf_textures[i].source);
		json += "],\"images\":[";
		for (size_t i = 0; i < images.size(); i++)
			json += fmt::format("{}{{\"name\":\"{}\",\"bufferView\":{},\"mimeType\":\"image/png\"}}",
				i > 0 ? "," : "", JsonEscape(images[i].name), images[i].buffer_view);
		json += "]";
	}

	// Accessors
	if (!accessors.empty())
	{
		json += ",\"accessors\":[";
		for (size_t i = 0; i < accessors.size(); i++)
		{
			const AccessorDef& a = accessors[i];
			if (i > 0)
				json += ",";
			json += fmt::format("{{\"bufferView\":{},\"componentType\":{},\"count\":{},\"type\":\"{}\"",
				a.buffer_view, a.component_type, a.count, a.type);
			if (a.normalized)
				json += ",\"normalized\":true";
			if (a.has_minmax)
				json += fmt::format(",\"min\":[{:.7g},{:.7g},{:.7g}],\"max\":[{:.7g},{:.7g},{:.7g}]",
					a.min_v[0], a.min_v[1], a.min_v[2], a.max_v[0], a.max_v[1], a.max_v[2]);
			json += "}";
		}
		json += "]";
	}

	// BufferViews
	if (!buffer_views.empty())
	{
		json += ",\"bufferViews\":[";
		for (size_t i = 0; i < buffer_views.size(); i++)
		{
			const BufferViewDef& bv = buffer_views[i];
			if (i > 0)
				json += ",";
			json += fmt::format("{{\"buffer\":0,\"byteOffset\":{},\"byteLength\":{}", bv.byte_offset, bv.byte_length);
			if (bv.target != 0)
				json += fmt::format(",\"target\":{}", bv.target);
			json += "}";
		}
		json += "]";
	}

	// Buffers (glTF 2.0 requires byteLength >= 1; omit if empty)
	if (!bin.empty())
		json += fmt::format(",\"buffers\":[{{\"byteLength\":{}}}]", bin.size());
	json += "}";

	// Pad JSON chunk with ASCII spaces to 4-byte alignment.
	while ((json.size() & 3u) != 0)
		json.push_back(' ');

	const u32 json_len = static_cast<u32>(json.size());
	const u32 bin_len = static_cast<u32>(bin.size());
	const u32 total_len = 12u + 8u + json_len + (bin_len > 0 ? (8u + bin_len) : 0u);

	const u32 glb_header[3] = {0x46546C67u, 2u, total_len}; // "glTF", v2, length
	const u32 json_hdr[2] = {json_len, 0x4E4F534Au}; // "JSON"

	std::FILE* fp = file.get();
	std::fwrite(glb_header, sizeof(u32), 3, fp);
	std::fwrite(json_hdr, sizeof(u32), 2, fp);
	std::fwrite(json.data(), 1, json_len, fp);
	if (bin_len > 0)
	{
		const u32 bin_hdr[2] = {bin_len, 0x004E4942u}; // "BIN\0"
		std::fwrite(bin_hdr, sizeof(u32), 2, fp);
		std::fwrite(bin.data(), 1, bin_len, fp);
	}

	const bool write_ok = std::ferror(fp) == 0;
	return std::fclose(file.release()) == 0 && write_ok;
}

std::vector<u32> GS3DScreenshot::CopyTextureRegion(const u8* source, u32 pitch,
	const u32* palette, const TextureRegion& region)
{
	std::vector<u32> pixels(region.Width() * region.Height());
	u32* dest = pixels.data();
	for (u32 y = region.v_min; y <= region.v_max; y++)
	{
		const u8* row = source + y * pitch;
		if (palette)
		{
			for (u32 x = region.u_min; x <= region.u_max; x++)
				*dest++ = palette[row[x]];
		}
		else
		{
			std::memcpy(dest, row + region.u_min * sizeof(u32), region.Width() * sizeof(u32));
			dest += region.Width();
		}
	}
	return pixels;
}
