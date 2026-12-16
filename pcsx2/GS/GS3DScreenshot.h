// SPDX-FileCopyrightText: 2002-2024 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "GS/GSRegs.h"

#include <string>
#include <unordered_map>
#include <vector>

// Collects the triangles drawn during one frame by the software renderer
// and writes them out as an OBJ/MTL/PNG set.
//
// The GS only ever sees screen-space vertices, so the view-space position of
// each vertex has to be recovered. Per vertex we keep the raw GS data (pixel
// position, depth buffer value and Q) and resolve everything when the frame
// is complete, so that draws which do not carry a usable Q can borrow the
// depth mapping from draws that do.
class GS3DScreenshot
{
public:
	struct Vert
	{
		float sx, sy; // GS pixel coordinates, XYOFFSET already removed.
		u32 z; // Depth buffer value, masked to the ZBUF format.
		float q; // RGBAQ.Q as submitted by the game.
		float u, v; // Texture coordinates, 1.0 = full texture size.
		u8 r, g, b, a;
	};

	struct Tri
	{
		Vert verts[3];
		bool culled = false;
	};

	enum class ColorMode : u8
	{
		Vertex, // Untextured: RGB is the final color (255 = 1.0).
		Modulate, // Textured: RGB scales the texture (128 = 1.0).
		Decal, // Textured: texture color is used as is.
	};

	// Per-draw state captured by the renderer before the vertices are
	// handed to the rasterizer.
	struct DrawInfo
	{
		bool texture_enabled = false;
		// Derived from the captured vertices when the capture is finalized.
		bool q_varies = false; // Q differs between vertices, so it carries 1/w.
		bool flat = false; // Z and Q are constant: 2D overlay (HUD, fades...).
		// Q and Z disagree with the rest of the frame (skies, effects drawn
		// with their own projection): projected onto the far plane instead.
		bool background = false;
		// Stencil shadow volume or non-color mask draw (RGB write-masked or subtractive shadow pass).
		bool shadow_mask = false;
		bool alpha_blend = false;
		bool additive_blend = false;
		bool z_write_disabled = false;
		bool alpha_test = false;
		u8 alpha_ref = 0;
		bool clamp_u = false;
		bool clamp_v = false;
		ColorMode color_mode = ColorMode::Vertex;
		u32 frame_block = 0; // FRAME.Block() of the draw's render target.
		int scissor_x0 = 0; // Inclusive scissor origin.
		int scissor_y0 = 0;
		int scissor_x1 = 0; // Exclusive scissor bounds; the frame size for the display target.
		int scissor_y1 = 0;
	};

	// Defines the bounds of a sub-region of a texture for the
	// CLAMP_REGION or REPEAT_REGION wrap mode.
	struct TextureRegion
	{
		u16 u_min, u_max, v_min, v_max;

		u32 Width() const { return u_max - u_min + 1; }
		u32 Height() const { return v_max - v_min + 1; }

		bool operator==(const TextureRegion& other) const
		{
			return (
				u_min == other.u_min && u_max == other.u_max &&
				v_min == other.v_min && v_max == other.v_max);
		}
	};

	struct Stats
	{
		u32 draws = 0;
		u32 triangles = 0;
		u32 dropped = 0; // Behind the camera, NaN, or degenerate.
		u32 texture_failures = 0;
		u32 exported_faces = 0;
		double fov = 60.0;
		std::string fov_method = "default";
		std::string output_format = "GLB";
	};

	bool IsEmpty() const;

	// Frame-level information.
	void SetFramebufferSize(int width, int height);
	void SetDisplayAspectRatio(float aspect);
	// Framebuffers shown by the PCRTC around the captured frame. Draws to
	// other targets are exported as offscreen render targets.
	void AddDisplayBlock(u32 block);

	// Starts a new draw; all following AddTri calls belong to it.
	void BeginDraw(const DrawInfo& info);
	void AddTri(const Tri& tri);
	void SetTextureName(std::string new_name, std::vector<u8> png_bytes = {}, bool has_alpha = false);
	void SetTextureRegion(const TextureRegion& region, u32 twidth, u32 theight);
	// The texture for the current draw could not be exported; the draw is
	// kept, but without a texture.
	void MarkTextureFailed();

	// Decode a cached texture region; pitch is in bytes, palette is null for RGBA.
	static std::vector<u32> CopyTextureRegion(const u8* source, u32 pitch,
		const u32* palette, const TextureRegion& region);

	static GS3DScreenshot::TextureRegion GetTextureRegionForCLAMP(
		GIFRegCLAMP CLAMP, u32 twidth, u32 theight);

	// Where textures/model files go.
	std::string m_dump_dir;

	// Dumps to .obj/.mtl files.
	// filename is without the file extension.
	bool DumpToFile(const std::string& filename);

	const Stats& GetStats() const { return m_stats; }

private:
	struct Draw
	{
		DrawInfo info;
		u32 texture_index = UINT32_MAX; // UINT32_MAX = no texture.
		// When exporting just a subregion of a texture, we need to
		// transform the UVs so [0,1]x[0,1] covers just that region
		// instead of the whole texture.
		//
		//    +------------+  <- original texture
		//    |            |
		//    |    +-----+ |  <- subregion used for wrapping
		//    |    |     | |
		//    |    +-----+ |
		//    +------------+
		float u_offset = 0.0f;
		float v_offset = 0.0f;
		float u_scale = 1.0f;
		float v_scale = 1.0f;
		u32 tex_width = 0; // Pixel dimensions of the exported texture (or subregion).
		u32 tex_height = 0;

		// Ranges over the vertices actually captured for the draw.
		u32 vertex_count = 0;
		float q_min = 0.0f, q_max = 0.0f;
		u32 z_min = 0, z_max = 0;
		float sx_min = 0.0f, sx_max = 0.0f, sy_min = 0.0f, sy_max = 0.0f;
		u8 a_min = 255;
		u8 rgb_max = 0;
	};

	struct StoredTri
	{
		Vert verts[3];
		u32 draw;
		bool culled;
	};

	// Linear mapping from depth buffer value to 1/w.
	struct DepthFit
	{
		bool valid = false;
		double a = 0.0, b = 0.0;
		double inlier_fraction = 0.0; // Vertices whose Q the fit predicts within 10%.
		u32 draws = 0; // Draws the fit was built from.
		u32 samples = 0;
	};

	struct ResolvedVert
	{
		float x, y, z;
		float u, v;
		float r, g, b, a;
	};

	struct ResolvedFace
	{
		u32 v[3];
		u32 vt[3];
		u32 draw;
		bool culled;
	};

	struct SceneExportData
	{
		int fb_w = 640, fb_h = 448;
		double cx = 320.0, cy = 224.0;
		double display_aspect = 4.0 / 3.0;
		double y_scale = 1.0;
		double fov = 60.0;
		double focal = 554.26;
		u32 fov_faces = 0;
		std::string fov_method = "default";
		double world_scale = 1.0;
		bool horizon_leveled = false;
		float cam_quat[4] = {0.0f, 0.0f, 0.0f, 1.0f}; // glTF [x, y, z, w]
		float z_near = 0.05f;
		float z_far = 1000.0f;
		u32 z_max = 0;
		std::vector<ResolvedVert> positions;
		std::vector<std::pair<float, float>> uvs;
		std::vector<ResolvedFace> faces;
	};

	std::vector<Draw> m_draws;
	std::vector<StoredTri> m_tris;
	int m_fb_width = 0;
	int m_fb_height = 0;
	float m_display_aspect = 4.0f / 3.0f;
	std::vector<u32> m_display_blocks;
	Stats m_stats;

	// List of all texture filenames used, plus optional in-memory PNG bytes for GLB.
	std::vector<std::string> m_textures;
	std::vector<std::vector<u8>> m_texture_pngs;
	std::vector<bool> m_texture_has_alpha;
	// Lookup the index of a string in m_textures by value.
	std::unordered_map<std::string, u32> m_texture_map;

	void FinalizeDraws();
	DepthFit FitDepth();
	SceneExportData BuildScene(const DepthFit& fit);
	bool DumpRawCSV(const std::string& filename) const;
	bool DumpOBJ(const std::string& filename, const DepthFit& fit, const SceneExportData& scene) const;
	bool DumpMTL(const std::string& filename) const;
	bool DumpGLB(const std::string& filename, const SceneExportData& scene) const;
};
