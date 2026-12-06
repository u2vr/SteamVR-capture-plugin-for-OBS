#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <vector>
#include <algorithm>

#include "../src/stabilizer_math.h"
#include "../src/d3d11_stabilizer.h"

static_assert(sizeof(vr_stab::ShaderParamsCB) % 16 == 0, "ShaderParamsCB must be 16-byte aligned");

using Microsoft::WRL::ComPtr;

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegToRad = kPi / 180.0f;
constexpr float kRadToDeg = 180.0f / kPi;

vr::HmdMatrix34_t make_pose_euler_deg(float pitch_deg, float yaw_deg, float roll_deg)
{
	float rx = pitch_deg * kDegToRad;
	float ry = yaw_deg * kDegToRad;
	float rz = roll_deg * kDegToRad;

	float cx = std::cos(rx), sx = std::sin(rx);
	float cy = std::cos(ry), sy = std::sin(ry);
	float cz = std::cos(rz), sz = std::sin(rz);

	vr_stab::Mat3 rxm{};
	rxm.m[0][0] = 1.0f; rxm.m[1][1] = cx; rxm.m[1][2] = -sx;
	rxm.m[2][1] = sx;   rxm.m[2][2] = cx;

	vr_stab::Mat3 rym{};
	rym.m[0][0] = cy;  rym.m[0][2] = sy;
	rym.m[1][1] = 1.0f;
	rym.m[2][0] = -sy; rym.m[2][2] = cy;

	vr_stab::Mat3 rzm{};
	rzm.m[0][0] = cz; rzm.m[0][1] = -sz;
	rzm.m[1][0] = sz; rzm.m[1][1] = cz;
	rzm.m[2][2] = 1.0f;

	vr_stab::Mat3 r = rym * rxm * rzm;
	vr::HmdMatrix34_t out{};
	for (int row = 0; row < 3; ++row) {
		for (int col = 0; col < 3; ++col) {
			out.m[row][col] = r.m[row][col];
		}
	}
	return out;
}

vr_stab::Mat3 pose_to_mat3(const vr::HmdMatrix34_t &pose)
{
	vr_stab::Mat3 r{};
	for (int row = 0; row < 3; ++row) {
		for (int col = 0; col < 3; ++col) {
			r.m[row][col] = pose.m[row][col];
		}
	}
	return r;
}

// Compute virtual camera pitch/yaw from R_virt = R_raw * R_reproj
float get_virtual_pitch_deg(const vr::HmdMatrix34_t &raw_pose, const vr_stab::Mat3 &r_reproj)
{
	vr_stab::Mat3 r_virt = pose_to_mat3(raw_pose) * r_reproj;
	vr_stab::Vec3 fwd = r_virt.col(2) * -1.0f;
	return std::asin(std::clamp(fwd.y, -1.0f, 1.0f)) * kRadToDeg;
}

float get_virtual_yaw_deg(const vr::HmdMatrix34_t &raw_pose, const vr_stab::Mat3 &r_reproj)
{
	vr_stab::Mat3 r_virt = pose_to_mat3(raw_pose) * r_reproj;
	vr_stab::Vec3 fwd = r_virt.col(2) * -1.0f;
	return std::atan2(-fwd.x, -fwd.z) * kRadToDeg;
}

float measure_peak_pitch_excursion(float amp_deg, float freq_hz, bool micro_enabled, float thresh_deg)
{
	vr_stab::PoseStabilizer stab;
	const float dt = 1.0f / 60.0f;
	const int total_frames = 120; // 2 seconds
	float peak_pitch = 0.0f;

	for (int i = 0; i < total_frames; ++i) {
		float t = i * dt;
		float pitch_deg = amp_deg * std::sin(2.0f * kPi * freq_hz * t);
		vr::HmdMatrix34_t pose = make_pose_euler_deg(pitch_deg, 0.0f, 0.0f);
		vr_stab::Mat3 r_reproj = stab.update(pose, dt, 65.0f, 75.0f, 8.5f, micro_enabled, thresh_deg);
		if (i >= 15) { // Skip initial transient
			float virt_pitch = std::fabs(get_virtual_pitch_deg(pose, r_reproj));
			peak_pitch = std::max(peak_pitch, virt_pitch);
		}
	}
	return peak_pitch;
}

struct WarpShaderTester {
	static constexpr uint32_t kTexSize = 64;
	static constexpr uint32_t kOutW = 64;
	static constexpr uint32_t kOutH = 36;

	ComPtr<ID3D11Device> dev;
	ComPtr<ID3D11DeviceContext> ctx;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11Buffer> cb;
	ComPtr<ID3D11SamplerState> sampler;
	ComPtr<ID3D11Texture2D> rt_tex;
	ComPtr<ID3D11RenderTargetView> rt_view;
	ComPtr<ID3D11Texture2D> staging_tex;

	bool init(ID3DBlob *vs_blob, ID3DBlob *ps_blob) {
		D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
		HRESULT hr = D3D11CreateDevice(
			nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
			&fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
		if (FAILED(hr))
			return false;

		if (FAILED(dev->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vs)))
			return false;
		if (FAILED(dev->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &ps)))
			return false;

		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = sizeof(vr_stab::ShaderParamsCB);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb)))
			return false;

		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(dev->CreateSamplerState(&sd, &sampler)))
			return false;

		D3D11_TEXTURE2D_DESC td{};
		td.Width = kOutW;
		td.Height = kOutH;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET;
		if (FAILED(dev->CreateTexture2D(&td, nullptr, &rt_tex)))
			return false;
		if (FAILED(dev->CreateRenderTargetView(rt_tex.Get(), nullptr, &rt_view)))
			return false;

		td.Usage = D3D11_USAGE_STAGING;
		td.BindFlags = 0;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging_tex)))
			return false;

		return true;
	}

	ComPtr<ID3D11ShaderResourceView> make_eye_srv(uint32_t (*pixel_fn)(float u, float v)) {
		std::vector<uint32_t> pixels(kTexSize * kTexSize);
		for (uint32_t y = 0; y < kTexSize; ++y) {
			float v = (y + 0.5f) / (float)kTexSize;
			for (uint32_t x = 0; x < kTexSize; ++x) {
				float u = (x + 0.5f) / (float)kTexSize;
				pixels[y * kTexSize + x] = pixel_fn(u, v);
			}
		}
		D3D11_TEXTURE2D_DESC td{};
		td.Width = kTexSize;
		td.Height = kTexSize;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_IMMUTABLE;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		D3D11_SUBRESOURCE_DATA init_data{};
		init_data.pSysMem = pixels.data();
		init_data.SysMemPitch = kTexSize * 4;

		ComPtr<ID3D11Texture2D> tex;
		HRESULT hr = dev->CreateTexture2D(&td, &init_data, &tex);
		assert(SUCCEEDED(hr));
		ComPtr<ID3D11ShaderResourceView> srv;
		hr = dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
		assert(SUCCEEDED(hr));
		return srv;
	}

	std::vector<uint32_t> render_and_readback(
		ID3D11ShaderResourceView *left_srv,
		ID3D11ShaderResourceView *right_srv,
		const vr_stab::ShaderParamsCB &params) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		HRESULT hr = ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
		assert(SUCCEEDED(hr));
		std::memcpy(mapped.pData, &params, sizeof(params));
		ctx->Unmap(cb.Get(), 0);

		D3D11_VIEWPORT vp{};
		vp.Width = (float)kOutW;
		vp.Height = (float)kOutH;
		vp.MaxDepth = 1.0f;

		ID3D11RenderTargetView *rtvs[1] = { rt_view.Get() };
		ID3D11Buffer *cbs[1] = { cb.Get() };
		ID3D11ShaderResourceView *srvs[2] = { left_srv, right_srv };
		ID3D11SamplerState *samps[1] = { sampler.Get() };

		ctx->OMSetRenderTargets(1, rtvs, nullptr);
		ctx->RSSetViewports(1, &vp);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->VSSetShader(vs.Get(), nullptr, 0);
		ctx->PSSetShader(ps.Get(), nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, cbs);
		ctx->PSSetShaderResources(0, 2, srvs);
		ctx->PSSetSamplers(0, 1, samps);
		ctx->Draw(3, 0);

		ctx->CopyResource(staging_tex.Get(), rt_tex.Get());
		hr = ctx->Map(staging_tex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
		assert(SUCCEEDED(hr));
		std::vector<uint32_t> out(kOutW * kOutH);
		for (uint32_t y = 0; y < kOutH; ++y) {
			const uint8_t *row = reinterpret_cast<const uint8_t *>(mapped.pData) + y * mapped.RowPitch;
			std::memcpy(&out[y * kOutW], row, kOutW * 4);
		}
		ctx->Unmap(staging_tex.Get(), 0);
		return out;
	}
};

uint32_t rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255)
{
	return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

vr_stab::ShaderParamsCB make_default_cb(int eye_mode, float stitch_dx, float seam_pct, float pitch_deg, float yaw_deg)
{
	vr_stab::ShaderParamsCB cb{};
	vr::HmdMatrix34_t pose = make_pose_euler_deg(pitch_deg, yaw_deg, 0.0f);
	for (int i = 0; i < 3; ++i) {
		cb.rot_row0[i] = pose.m[0][i];
		cb.rot_row1[i] = pose.m[1][i];
		cb.rot_row2[i] = pose.m[2][i];
	}
	cb.proj_left[0] = -1.0f;  cb.proj_left[1] = 1.0f;  cb.proj_left[2] = 1.0f;  cb.proj_left[3] = -1.0f;
	cb.proj_right[0] = -1.0f; cb.proj_right[1] = 1.0f; cb.proj_right[2] = 1.0f; cb.proj_right[3] = -1.0f;
	cb.stitch_params[0] = stitch_dx;
	cb.stitch_params[1] = 0.0f;
	cb.stitch_params[2] = 0.08f; // feather
	cb.stitch_params[3] = 0.06f; // zoom_margin
	cb.view_params[0] = 1.0f;    // eye_aspect
	cb.view_params[1] = 16.0f / 9.0f; // out_aspect
	cb.view_params[2] = 0.0f;
	cb.view_params[3] = 0.0f;
	cb.mode_flags[0] = eye_mode;
	cb.mode_flags[1] = 0; // Clamp
	cb.seam_params[0] = seam_pct;
	return cb;
}

} // namespace

int main()
{
	// 1. Verify HLSL Vertex Shader & Pixel Shader compile with zero errors
	ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
	HRESULT hr = D3DCompile(
		vr_stab::kStabilizerHLSL,
		std::strlen(vr_stab::kStabilizerHLSL),
		"StabilizerShader",
		nullptr,
		nullptr,
		"VSMain",
		"vs_5_0",
		D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
		0,
		&vs_blob,
		&err_blob
	);
	if (FAILED(hr)) {
		std::printf("VS Compile Failed: %s\n", err_blob ? (const char *)err_blob->GetBufferPointer() : "unknown");
		return 1;
	}
	std::printf("[PASS] Vertex Shader compiled (%zu bytes)\n", vs_blob->GetBufferSize());

	err_blob.Reset();
	hr = D3DCompile(
		vr_stab::kStabilizerHLSL,
		std::strlen(vr_stab::kStabilizerHLSL),
		"StabilizerShader",
		nullptr,
		nullptr,
		"PSMain",
		"ps_5_0",
		D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
		0,
		&ps_blob,
		&err_blob
	);
	if (FAILED(hr)) {
		std::printf("PS Compile Failed: %s\n", err_blob ? (const char *)err_blob->GetBufferPointer() : "unknown");
		return 1;
	}
	std::printf("[PASS] Pixel Shader compiled (%zu bytes)\n", ps_blob->GetBufferSize());

	// 2. Verify PoseStabilizer math
	vr_stab::PoseStabilizer stab;
	vr::HmdMatrix34_t ident{};
	ident.m[0][0] = 1.0f;
	ident.m[1][1] = 1.0f;
	ident.m[2][2] = 1.0f;

	vr_stab::Mat3 r0 = stab.update(ident, 1.0f / 90.0f, 65.0f, 75.0f, 8.5f);
	assert(std::fabs(r0.m[0][0] - 1.0f) < 1e-4f);
	assert(std::fabs(r0.m[1][1] - 1.0f) < 1e-4f);
	assert(std::fabs(r0.m[2][2] - 1.0f) < 1e-4f);

	// Simulate sudden 2-degree pitch UP of the HMD (+alpha around +X)
	float alpha = 2.0f * (3.1415926535f / 180.0f);
	vr::HmdMatrix34_t pitch_up = ident;
	pitch_up.m[1][1] =  std::cos(alpha);
	pitch_up.m[1][2] = -std::sin(alpha);
	pitch_up.m[2][1] =  std::sin(alpha);
	pitch_up.m[2][2] =  std::cos(alpha);

	vr_stab::Mat3 r_reproj = stab.update(pitch_up, 1.0f / 90.0f, 80.0f, 75.0f, 8.5f);
	// Forward ray (0, 0, -1) in virtual camera should map to negative Y in HMD space (lower half of HMD view)
	float hmd_y = r_reproj.m[1][2] * (-1.0f);
	assert(hmd_y < -0.02f);
	std::printf("[PASS] Stabilizer pitch-up compensation verified (hmd_y = %.4f)\n", hmd_y);

	// 3. Simulated talking vibration (4 Hz, +/- 0.8 deg Pitch over 2s at 60 fps)
	float peak_off = measure_peak_pitch_excursion(0.8f, 4.0f, false, 1.0f);
	float peak_on = measure_peak_pitch_excursion(0.8f, 4.0f, true, 1.0f);
	assert(peak_on < 0.15f);
	assert(peak_on < peak_off * 0.4f);
	std::printf("[PASS] Talking vibration damped (off=%.4f deg, on=%.4f deg)\n", peak_off, peak_on);

	// 4. Threshold sensitivity monotonicity (4 Hz, +/- 1.2 deg Pitch)
	float peak_low_thresh = measure_peak_pitch_excursion(1.2f, 4.0f, true, 0.4f);
	float peak_high_thresh = measure_peak_pitch_excursion(1.2f, 4.0f, true, 2.0f);
	assert(peak_high_thresh < peak_low_thresh);
	std::printf("[PASS] Threshold monotonicity verified (thresh=0.4 -> %.4f deg, thresh=2.0 -> %.4f deg)\n",
		    peak_low_thresh, peak_high_thresh);

	// 5. Speech while turning head: 25 deg Yaw turn + 4 Hz +/- 0.8 deg Pitch oscillation
	{
		vr_stab::PoseStabilizer turn_stab;
		const float dt = 1.0f / 60.0f;
		float max_pitch_err = 0.0f;
		float final_yaw = 0.0f;
		for (int i = 0; i < 120; ++i) {
			float t = i * dt;
			// Smooth 25-deg yaw turn over first 0.6s, hold at 25 deg
			float u = std::clamp(t / 0.6f, 0.0f, 1.0f);
			float yaw_deg = 25.0f * (u * u * (3.0f - 2.0f * u));
			float pitch_deg = 0.8f * std::sin(2.0f * kPi * 4.0f * t);
			vr::HmdMatrix34_t pose = make_pose_euler_deg(pitch_deg, yaw_deg, 0.0f);
			vr_stab::Mat3 r_reproj = turn_stab.update(pose, dt, 65.0f, 75.0f, 8.5f, true, 1.0f);
			if (i >= 15) {
				max_pitch_err = std::max(max_pitch_err, std::fabs(get_virtual_pitch_deg(pose, r_reproj)));
			}
			final_yaw = get_virtual_yaw_deg(pose, r_reproj);
		}
		assert(std::fabs(final_yaw - 25.0f) < 2.0f);
		assert(max_pitch_err < 0.25f);
		std::printf("[PASS] Turn while talking verified (final_yaw=%.2f deg, max_pitch=%.4f deg)\n",
			    final_yaw, max_pitch_err);
	}

	// 6. Overscan clamp safety (micro_thresh=3.0, max_angle_deg=2.0)
	{
		vr_stab::PoseStabilizer clamp_stab;
		const float dt = 1.0f / 60.0f;
		float max_reproj_deg = 0.0f;
		for (int i = 0; i < 60; ++i) {
			float yaw_deg = (i < 10) ? 0.0f : 15.0f;
			vr::HmdMatrix34_t pose = make_pose_euler_deg(0.0f, yaw_deg, 0.0f);
			vr_stab::Mat3 r_reproj = clamp_stab.update(pose, dt, 90.0f, 75.0f, 2.0f, true, 3.0f);
			vr_stab::Quat q_rep = vr_stab::Quat::from_mat3(r_reproj);
			float ang_deg = vr_stab::Quat::angle_between(vr_stab::Quat(), q_rep) * kRadToDeg;
			max_reproj_deg = std::max(max_reproj_deg, ang_deg);
		}
		assert(max_reproj_deg <= 2.05f);
		std::printf("[PASS] Overscan clamp safety verified (max_reproj=%.4f deg <= 2.05)\n", max_reproj_deg);
	}

	// 7. Mid-session toggle safety (no sudden spike when enabling micro-shake at rotated pose)
	{
		vr_stab::PoseStabilizer toggle_stab;
		const float dt = 1.0f / 60.0f;
		vr::HmdMatrix34_t rot_pose = make_pose_euler_deg(12.0f, -30.0f, 3.0f);
		for (int i = 0; i < 60; ++i) {
			toggle_stab.update(rot_pose, dt, 65.0f, 75.0f, 8.5f, false, 1.5f);
		}
		vr_stab::Mat3 r_before = toggle_stab.update(rot_pose, dt, 65.0f, 75.0f, 8.5f, false, 1.5f);
		vr_stab::Mat3 r_after  = toggle_stab.update(rot_pose, dt, 65.0f, 75.0f, 8.5f, true, 1.5f);
		float jump_deg = vr_stab::Quat::angle_between(
			vr_stab::Quat::from_mat3(r_before),
			vr_stab::Quat::from_mat3(r_after)) * kRadToDeg;
		assert(jump_deg < 0.05f);
		std::printf("[PASS] Mid-session toggle safety verified (jump=%.5f deg)\n", jump_deg);
	}

	// D3D11 WARP shader tests for inverted eye compositing & configurable seam
	WarpShaderTester gpu;
	bool warp_ok = gpu.init(vs_blob.Get(), ps_blob.Get());
	assert(warp_ok);

	auto srv_green = gpu.make_eye_srv([](float, float) { return rgba(0, 255, 0); });
	auto srv_right_ham = gpu.make_eye_srv([](float u, float) {
		return (u < 0.12f) ? rgba(0, 0, 0) : rgba(0, 0, 255);
	});
	auto srv_left_ham = gpu.make_eye_srv([](float u, float) {
		return (u > 0.88f) ? rgba(0, 0, 0) : rgba(0, 0, 255);
	});
	auto srv_right_thin_ham = gpu.make_eye_srv([](float u, float) {
		return (u < 0.01f) ? rgba(0, 0, 0) : rgba(0, 0, 255);
	});

	auto px_g = [](uint32_t c) -> int { return (int)((c >> 8) & 0xFF); };
	auto px_b = [](uint32_t c) -> int { return (int)((c >> 16) & 0xFF); };

	// 8. Mode 0 HAM coverage under head rotation (yaw=+8 deg, pitch=+5 deg)
	{
		auto cb = make_default_cb(0, 0.18f, 0.40f, 5.0f, 8.0f);
		auto img = gpu.render_and_readback(srv_green.Get(), srv_right_ham.Get(), cb);
		for (uint32_t c : img) {
			assert(px_g(c) + px_b(c) >= 230); // Zero black bar leakage
		}
		uint32_t mid_y = WarpShaderTester::kOutH / 2;
		uint32_t left_px = img[mid_y * WarpShaderTester::kOutW + 1];
		uint32_t right_px = img[mid_y * WarpShaderTester::kOutW + (WarpShaderTester::kOutW - 2)];
		assert(px_g(left_px) > 240 && px_b(left_px) < 15);
		assert(px_b(right_px) > 240 && px_g(right_px) < 15);
		std::printf("[PASS] Mode 0 HAM coverage under head rotation verified (zero black pixels)\n");
	}

	// 9. Parametric seam shift (35% vs 55%)
	{
		auto find_transition_x = [&](float seam_pct) -> int {
			auto cb = make_default_cb(0, 0.18f, seam_pct, 0.0f, 0.0f);
			auto img = gpu.render_and_readback(srv_green.Get(), srv_right_ham.Get(), cb);
			uint32_t mid_y = WarpShaderTester::kOutH / 2;
			for (uint32_t x = 0; x < WarpShaderTester::kOutW; ++x) {
				uint32_t c = img[mid_y * WarpShaderTester::kOutW + x];
				if (px_b(c) > px_g(c))
					return (int)x;
			}
			return -1;
		};
		int x35 = find_transition_x(0.35f);
		int x55 = find_transition_x(0.55f);
		assert(x35 > 0 && x55 > x35 + 4);
		std::printf("[PASS] Parametric seam shift verified (35%%->x=%d, 55%%->x=%d)\n", x35, x55);
	}

	// 10. Mode 1 symmetry + HAM coverage under head rotation (yaw=-8 deg, pitch=-5 deg)
	{
		auto cb = make_default_cb(1, 0.18f, 0.40f, -5.0f, -8.0f);
		auto img = gpu.render_and_readback(srv_left_ham.Get(), srv_green.Get(), cb);
		for (uint32_t c : img) {
			assert(px_g(c) + px_b(c) >= 230); // Zero black bar leakage
		}
		uint32_t mid_y = WarpShaderTester::kOutH / 2;
		uint32_t left_px = img[mid_y * WarpShaderTester::kOutW + 1];
		uint32_t right_px = img[mid_y * WarpShaderTester::kOutW + (WarpShaderTester::kOutW - 2)];
		assert(px_b(left_px) > 240 && px_g(left_px) < 15);
		assert(px_g(right_px) > 240 && px_b(right_px) < 15);
		std::printf("[PASS] Mode 1 symmetry + HAM coverage verified (zero black pixels)\n");
	}

	// 11. Out-of-bounds clamp safety (stitch_dx=0.30, seam_pct=0.15 < stitch_dx)
	{
		auto cb = make_default_cb(0, 0.30f, 0.15f, 0.0f, 0.0f);
		auto img = gpu.render_and_readback(srv_green.Get(), srv_right_thin_ham.Get(), cb);
		for (uint32_t c : img) {
			assert(px_g(c) + px_b(c) >= 230);
		}
		std::printf("[PASS] Out-of-bounds seam clamp safety verified (zero black pixels)\n");
	}

	std::printf("[ALL TESTS PASSED]\n");
	return 0;
}
