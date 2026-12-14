// web library shell: attach the renderer to any canvas element and drive it
// from js. this owns no window, no input, and no main loop — the host page
// schedules frames and optionally supplies a fetch function to control
// transport and caching.
//
// build: ./build.sh  ->  web/earth.js + web/earth.wasm
// host: web/js/engine.js creates the view; the full api is the binding list
// at the bottom. setters only store, so they're safe any time. motion and
// picks no-op (null) until ready(), and setPose before it measures from a
// stand-in radius, so the host poses the camera once ready() turns true

#include <fstream>
#include <time.h>
#include <unordered_map>
#include <unordered_set>
#include <sys/stat.h>

#include <emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/bind.h>
#include <GLES3/gl3.h>

#include <math.h>
#include <Eigen/Dense>
using namespace Eigen;
#include "rocktree_util.h"
#include "earth_camera.h"
#include "earth_core.h"
#include "earth_stl.h"

using emscripten::val;

// fetches delegated to a js function (path, token); js answers by calling
// Module.deliverFetch(token, ok, uint8array). single-threaded on the js main
// thread, so no locking. the token is the request's only id: the pending map
// holds what to call when its bytes arrive
struct js_fetcher_t : fetcher_t {
	val fn = val::undefined();
	struct pending_t { fetch_done_t done; std::atomic<int> *phase; };
	std::map<int, pending_t> pending;
	int next_token = 0;

	void fetch(const std::string &path, fetch_done_t done, std::atomic<int> *phase) override {
		auto token = next_token++;
		pending[token] = { std::move(done), phase };
		fn(path, token);
	}

	// the page says where a request is (cache lookup, network): the lod
	// overlay shows it
	void notePhase(int token, int phase) {
		auto it = pending.find(token);
		if (it != pending.end() && it->second.phase) *it->second.phase = phase;
	}

	void deliver(int token, bool ok, val bytes) {
		auto it = pending.find(token);
		if (it == pending.end()) return;
		auto done = std::move(it->second.done);
		pending.erase(it);
		if (!ok) {
			done(false, nullptr, 0);
			return;
		}
		auto vec = emscripten::convertJSArrayToNumberVector<uint8_t>(bytes);
		done(true, vec.data(), vec.size());
	}
};
static js_fetcher_t js_fetcher;

// must be set before createView: msaa is a webgl context attribute, not
// state that can be toggled on a live context. on by default — the shimmer
// on distant building silhouettes is geometric aliasing, which no amount of
// texture filtering reaches (see tools/shimmer.mjs). ?msaa=0 opts out
static bool g_antialias = true;

struct EarthView {
	render_ctx_t ctx = {};
	camera_t camera = {
		{ 1329866.230289, -4643494.267515, 4154677.131562 }, // nyc
		{ 0.219862, 0.419329, 0.312226 },
		0.25 * M_PI,
	};
	earth_core_t earth;
	std::shared_ptr<stl_job_t> stl_job; // the stl export in progress or done
	EMSCRIPTEN_WEBGL_CONTEXT_HANDLE gl = 0;
	// the host's lod scale; the engine gets it times clay_lod in clay mode,
	// where nothing but the mesh shows and its coarsening is plain to see.
	// 2^-1.5 is a level and a half finer: ~8x the tiles
	double lod_scale = 1.0;
	static constexpr double clay_lod = 0.35355339059327373;
	void applyLod() { earth.lod_scale = lod_scale * (ctx.clay_on ? clay_lod : 1.0); }

	void init(const std::string &canvas_selector) {
		EmscriptenWebGLContextAttributes attr;
		emscripten_webgl_init_context_attributes(&attr);
		attr.depth = 1;
		attr.antialias = g_antialias;
		// webgl 2 (gles 3.0). note the textures turn out to be power-of-two
		// (256x512 and friends, measured over 295 tiles), so webgl 1 could
		// have mipmapped them too — this buys the bitwise mask ops, the
		// gpu-timing extension, and multiview for stereo, not mipmapping
		attr.majorVersion = 2;
		gl = emscripten_webgl_create_context(canvas_selector.c_str(), &attr);
		if (gl <= 0) {
			fprintf(stderr, "webgl context creation failed on '%s' (%d)\n", canvas_selector.c_str(), (int)gl);
			abort();
		}
		emscripten_webgl_make_context_current(gl);
		ctx.msaa_samples = g_antialias ? 4 : 0; // the offscreen passes match the context
		ctx.gpu.ok = emscripten_webgl_enable_extension(gl, "EXT_disjoint_timer_query_webgl2");
		renderInit(ctx);
		earth.load();
	}

	double planetRadius() {
		return earth.planetRadius();
	}

	bool ready() { return earth.ready(); }

	// tube mode (the inception effect): roll a geodetic rectangle of terrain
	// into a cylinder. corners in degrees, any order; ewAxis picks whether
	// the tube axis runs east-west or north-south; curl 0..1 animates flat
	// slab -> closed tube. getTubeInfo reports the derived geometry so the
	// host can place the camera (radius = tube axis height)
	void setTubeRect(double lat0, double lon0, double lat1, double lon1, bool ewAxis) {
		earth.tube.setTubeRect(lat0 * M_PI / 180.0, lon0 * M_PI / 180.0,
			lat1 * M_PI / 180.0, lon1 * M_PI / 180.0, ewAxis);
	}
	// rolling or unrolling switches the hug datum (sphere radius vs tube
	// radial), so a locked gap from the other mode is meaningless: re-lock
	void setTubeEnabled(bool on) { earth.tube.on = on; follow_height = NAN; }
	// force the ground measurement with whatever mesh is resident — the
	// host's escape hatch when a stuck download keeps coverage incomplete
	void lockTubeGround() { earth.tube.tubeLockGround(false); }
	void setTubeCurl(double c) { earth.tube.curl = fmax(0.0, fmin(c, 1.0)); }

	// body mode (see earth_tube.h): the rect wrapped onto a figure rather
	// than rolled into a cylinder. the host bakes the figure's geometry
	// image and hands it over through these: bodyBuffer allocates a w×h
	// image and returns views onto both planes (positions, normals; four
	// floats a texel, row j = v, column i = u) for the host to fill in
	// place — the views die on the next memory growth, so fill and commit
	// straight away — and bodyCommit marks it for upload at the next draw
	val bodyBuffer(int w, int h) {
		w = std::max(2, std::min(w, 4096));
		h = std::max(2, std::min(h, 4096));
		earth.tube.body_w = w;
		earth.tube.body_h = h;
		earth.tube.body_pos.assign((size_t)w * h * 4, 0.0f);
		earth.tube.body_nrm.assign((size_t)w * h * 4, 0.0f);
		val o = val::object();
		o.set("pos", val(emscripten::typed_memory_view(earth.tube.body_pos.size(), earth.tube.body_pos.data())));
		o.set("nrm", val(emscripten::typed_memory_view(earth.tube.body_nrm.size(), earth.tube.body_nrm.data())));
		return o;
	}
	// the loop bands, see earth_tube body_bands: legs below v = split, arm
	// rows v in [arm_lo, arm_hi), the arms' share of u
	void bodyCommit(double split, double arm_lo, double arm_hi, double arm_u) {
		earth.tube.body_bands[0] = split;
		earth.tube.body_bands[1] = arm_lo;
		earth.tube.body_bands[2] = arm_hi;
		earth.tube.body_bands[3] = arm_u;
		earth.tube.body_dirty = true;
	}
	bool bodyReady() { return earth.tube.body_w > 1 && earth.tube.body_h > 1; }
	// which shape the rect's roll goes to; takes effect with the next frame
	void setTubeBody(bool on) { earth.tube.body = on; follow_height = NAN; }

	// tunnel mode (see earth_tube tunnelUpdate): the tube that follows the
	// camera. flight is the ordinary ground-frame kind; the shader's roll
	// and the rect-driven node selection are the tube's
	void setTunnel(bool on, double circumference) {
		earth.tube.tunnel_circumference = fmax(50.0, circumference);
		if (on && !earth.tube.tunnel_on) { earth.tube.tunnel_ground_measured = false; earth.tube.tunnel_heading_set = false; }
		earth.tube.tunnel_on = on;
		earth.tube.on = on;
		earth.tube.ground_locked = on;
		camera.airplane = false;
		follow_height = NAN;
		if (on) earth.tube.tunnelUpdate(camera, 0);
	}
	void setTunnelCircumference(double c) {
		earth.tube.tunnel_circumference = fmax(50.0, c);
	}
	// which way the roll goes: across the heading (the ground ahead curls
	// up in front of you) or around it (you look down the pipe)
	void setTunnelAcross(bool across) {
		earth.tube.tunnel_across = across;
		if (earth.tube.tunnel_on) earth.tube.tunnelUpdate(camera, 0);
	}
	// how far the pipe runs each way when looking down it, in circumferences
	void setTunnelLength(double k) {
		earth.tube.tunnel_length = fmax(1.0, k);
		if (earth.tube.tunnel_on) earth.tube.tunnelUpdate(camera, 0);
	}
	// how slowly the tube's heading follows the camera's (ms; 0 at once)
	void setTunnelLag(double ms) {
		earth.tube.tunnel_lag_ms = fmax(0.0, ms);
	}
	val getTunnelInfo() {
		val o = val::object();
		o.set("on", earth.tube.tunnel_on);
		o.set("circumference", earth.tube.tunnel_circumference);
		o.set("across", earth.tube.tunnel_across);
		o.set("lagMs", earth.tube.tunnel_lag_ms);
		o.set("length", earth.tube.tunnel_length);
		o.set("radius", earth.tube.tunnel_circumference / (2.0 * M_PI));
		o.set("groundAlt", earth.tube.tunnel_ground_radius - planetRadius());
		o.set("groundMeasured", earth.tube.tunnel_ground_measured);
		o.set("nodesWanted", earth.stat.nodes_wanted);
		o.set("nodesLoaded", earth.stat.nodes_loaded);
		return o;
	}
	// the camera in unrolled tube coordinates (see tube_t::tubePose):
	// where on the original rect the imagery around the camera came from.
	// null outside tube mode — hosts fall back to getPose for the marker
	val getTubePose() {
		double lat, lon, heading;
		auto ok = earth.tube.body
			? earth.tube.bodyPose(camera.eye, camera.direction, lat, lon, heading)
			: earth.tube.tubePose(camera.eye, camera.direction, lat, lon, heading);
		if (!ok) return val::null();
		val o = val::object();
		o.set("lat", lat * 180.0 / M_PI);
		o.set("lon", lon * 180.0 / M_PI);
		o.set("heading", heading * 180.0 / M_PI);
		return o;
	}

	val getTubeInfo() {
		val o = val::object();
		o.set("radius", earth.tube.radius);
		o.set("halfLen", earth.tube.half_len);
		o.set("halfWid", earth.tube.half_wid);
		// ground level at the rect center in the same terms as setPose's alt
		// (meters above the planetoid sphere) — spawn heights add onto this.
		// only meaningful once groundLocked (measured off the loaded mesh)
		o.set("groundAlt", earth.tube.ground_radius - planetRadius());
		o.set("groundLocked", earth.tube.ground_locked);
		o.set("body", earth.tube.body);
		// last walk's want/have node counts — in tube mode that's exactly
		// the rect's download progress
		o.set("nodesWanted", earth.stat.nodes_wanted);
		o.set("nodesLoaded", earth.stat.nodes_loaded);
		return o;
	}
	// stl export (see earth_core's and earth_stl.h): the rect to keep
	// loaded, corners in degrees, and the detail to load it to (meters per
	// texel)
	void setExportRect(double lat0, double lon0, double lat1, double lon1, double mpt) {
		earth.setExportRect(lat0 * M_PI / 180.0, lon0 * M_PI / 180.0,
			lat1 * M_PI / 180.0, lon1 * M_PI / 180.0, mpt);
	}
	void clearExportRect() { earth.clearExportRect(); }
	val getExportInfo() {
		val o = val::object();
		o.set("on", earth.export_on);
		o.set("halfE", earth.export_half_e);
		o.set("halfN", earth.export_half_n);
		o.set("nodesWanted", earth.stat_export_wanted);
		o.set("nodesLoaded", earth.stat_export_loaded);
		o.set("capped", earth.stat_export_capped);
		o.set("finestMpt", earth.stat_export_mpt);
		return o;
	}
	// {lo, hi, area}: the rect's lowest and highest point, meters above
	// the sphere, and its surface's area, m², or null while nothing is
	// loaded
	val getExportRelief() {
		double lo, hi, area;
		if (!earth.exportRelief(lo, hi, area)) return val::null();
		val o = val::object();
		o.set("lo", lo);
		o.set("hi", hi);
		o.set("area", area);
		return o;
	}
	// the soup the wrap would get, unscaled (meters, the rect's frame), as
	// {pos: Float32Array, tris: Uint32Array}: for looking at it offline
	val getExportSoup(double pad_m) {
		std::vector<float> pos;
		std::vector<uint32_t> tris;
		earth.exportSoup(pad_m, pos, tris);
		val o = val::object();
		o.set("pos", val::global("Float32Array").new_(emscripten::typed_memory_view(pos.size(), pos.data())));
		o.set("tris", val::global("Uint32Array").new_(emscripten::typed_memory_view(tris.size(), tris.data())));
		return o;
	}
	// start wrapping the rect into a solid, on a thread of its own: the
	// model's scale (mm per ground meter), vertical exaggeration, base
	// thickness, and the wrap's alpha and offset (mm). false if there's
	// nothing loaded or one is already running. poll getStlStatus, then
	// takeStl
	bool startStl(double mm_per_m, double exag, double base, double alpha, double offset,
			const std::string &header) {
		if (stl_job && stl_job->state == stl_running) return false;
		auto job = std::make_shared<stl_job_t>();
		auto pad_m = stlPad(alpha, offset) / mm_per_m;
		if (!earth.exportSoup(pad_m, job->pos, job->tris)) return false;
		for (size_t i = 0; i < job->pos.size(); i += 3) {
			job->pos[i] *= mm_per_m;
			job->pos[i + 1] *= mm_per_m;
			job->pos[i + 2] *= mm_per_m * exag;
		}
		job->half_x = earth.export_half_e * mm_per_m;
		job->half_y = earth.export_half_n * mm_per_m;
		job->base = base;
		job->alpha = alpha;
		job->offset = offset;
		job->header = header;
		printf("stl: wrapping %zu triangles, alpha %.3f mm, offset %.3f mm\n",
			job->tris.size() / 3, alpha, offset);
		if (!stlStart(job)) return false;
		stl_job = job;
		return true;
	}
	void cancelStl() {
		if (stl_job) stl_job->cancel = true;
	}
	// {state: idle|running|done|failed|cancelled, phase: prep|wrap|cut|write,
	// steiner, estimate, ...}: the wrap's progress is the points it has
	// added against a rough ceiling on how many it will
	val getStlStatus() {
		val o = val::object();
		if (!stl_job) {
			o.set("state", std::string("idle"));
			return o;
		}
		auto &j = *stl_job;
		static const char *states[] = {"running", "done", "failed", "cancelled"};
		static const char *phases[] = {"prep", "wrap", "cut", "write"};
		auto state = j.state.load();
		o.set("state", std::string(states[state]));
		o.set("phase", std::string(phases[j.phase.load()]));
		o.set("steiner", (double)j.steiner.load());
		if (state == stl_running) {
			o.set("estimate", (double)j.steiner_estimate);
			return o;
		}
		o.set("faces", (double)j.faces);
		o.set("closed", j.closed);
		o.set("dropped", (double)j.dropped);
		o.set("error", j.error);
		o.set("msPrep", j.ms_prep);
		o.set("msWrap", j.ms_wrap);
		o.set("msCut", j.ms_cut);
		return o;
	}
	// the finished stl's bytes as a fresh Uint8Array, and the job let go;
	// null unless one is done
	val takeStl() {
		if (!stl_job || stl_job->state != stl_done) return val::null();
		auto &b = stl_job->stl;
		auto out = val::global("Uint8Array").new_(emscripten::typed_memory_view(b.size(), b.data()));
		stl_job.reset();
		return out;
	}
	void clearStl() {
		if (stl_job && stl_job->state != stl_running) stl_job.reset();
	}

	// --- path overlay ---------------------------------------------------
	// a dropped track: flat [lat, lon, ele, ...] triples in degrees/meters
	// (a nan lat starts a new polyline, which is how a gpx's track segments
	// come across). style is separate so the panel's sliders don't re-upload
	// the points; drape pins the line to the mesh instead of to the file's
	// own elevations (see earth_core's path overlay)
	void setPath(val lla) {
		earth.setPath(emscripten::convertJSArrayToNumberVector<double>(lla));
	}
	void clearPath() { earth.setPath({}); }
	// mark where the follow camera is aiming with a disc in the path's
	// color, placed by fractional point index so it lands on the drawn line
	// itself rather than wherever the caller thinks the line is
	void setPathCursorIndex(double idx) { earth.setPathCursorIndex(idx); }
	void clearPathCursor() { earth.clearPathCursor(); }
	void setPathStyle(int rgb, double opacity, double width_px, bool drape) {
		earth.setPathStyle((rgb >> 16 & 0xff) / 255.0f, (rgb >> 8 & 0xff) / 255.0f,
			(rgb & 0xff) / 255.0f, (float)opacity, (float)width_px, drape);
	}

	// ground altitude measured under path point i (meters above the
	// planetoid sphere, the same datum as setPose's alt), or nan where the
	// drape hasn't reached that point yet. the follow camera reads it so it
	// rides the terrain rather than the track's gps altitudes; nan rather
	// than a fallback because the caller has the file's own elevations and
	// is the one that should decide when to stop using them
	double getPathGroundAlt(int i) {
		if (i < 0 || (size_t)i >= earth.path_ground.size()) return NAN;
		if (!earth.path_drape || earth.path_ground[i] <= 0) return NAN;
		return earth.path_ground[i] - planetRadius();
	}

	// the sun at the camera, degrees: azimuth clockwise from north, elevation
	// above the horizon (negative at night)
	void setSun(double az_deg, double el_deg) {
		earth.sun_az = az_deg * M_PI / 180.0;
		earth.sun_el = el_deg * M_PI / 180.0;
	}
	// the sky pass, the aerial perspective on the terrain, the sun's tint on
	// the ground, and how far one can see at sea level (km)
	void setAtmosphere(bool sky, bool haze, bool tint, double visibility_km) {
		earth.sky_on = sky;
		earth.haze_on = haze;
		earth.tint_on = tint;
		earth.visibility_m = fmax(1000.0, visibility_km * 1000.0);
	}
	void setDebugLod(bool on) { earth.debug_lod = on; }
	// 1 = the standard target; 2 = half the linear resolution, which is a
	// quarter of the tiles. the pixel budget of a view is the whole story on
	// how long it takes to arrive, so this is the knob that decides whether a
	// deep zoom settles in seconds or minutes
	void setLodScale(double s) { lod_scale = s > 0.05 ? s : 0.05; applyLod(); }
	double getLodScale() { return lod_scale; }
	// M key: mipmaps + anisotropy on the uncompressed texture path. the dxt
	// path has no mip chain to switch to (crn ships a single level and
	// glGenerateMipmap rejects compressed textures), so pair this with ?jpg
	// to actually see the difference
	void setMipmaps(bool on) { ctx.mipmaps_on = on; }
	// U key: every mesh one colour (0xrrggbb), lit, for the shapes alone
	void setClay(bool on, int rgb) {
		ctx.clay_on = on;
		ctx.clay_rgb[0] = (rgb >> 16 & 0xff) / 255.0f;
		ctx.clay_rgb[1] = (rgb >> 8 & 0xff) / 255.0f;
		ctx.clay_rgb[2] = (rgb & 0xff) / 255.0f;
		ctx.accum.samples = 0;
		applyLod();
	}

	// --- test/profiling hooks -------------------------------------------
	// the engine's own frame accounting, read back rather than only printed
	// to the console. the section times are the last 2s window's per-frame
	// averages (see earth_core's avg); note `draw` is command-submission
	// time, not gpu time — webgl is asynchronous, so it measures the cost of
	// crossing into the browser, which is what the per-node bind sequence
	// dominates. the node counts are the current frame's
	val getStats() {
		val o = val::object();
		o.set("bfsMs", earth.avg.bfs);
		o.set("dlMs", earth.avg.dl);
		o.set("evictMs", earth.avg.evict);
		o.set("drawMs", earth.avg.draw);
		o.set("fps", earth.avg.frames);
		o.set("octantsWalked", (double)earth.avg.oct);
		o.set("nodesCulled", (double)earth.avg.cull);
		o.set("nodesLodTested", (double)earth.avg.lod);
		o.set("nodesWanted", earth.stat.nodes_wanted);
		o.set("nodesLoaded", earth.stat.nodes_loaded);
		o.set("nodesShadowOnly", earth.stat.nodes_shadow);
		o.set("shadowFit", val::array(std::vector<double>(earth.stat.shadow_fit, earth.stat.shadow_fit + 4)));
		o.set("nodesDrawn", (int)earth.drawn_nodes.size());
		o.set("sceneComplete", earth.scene_complete);
		// the rest of the download picture (the 2s "tiles:" console line)
		o.set("nodesStub", earth.stat.nodes_stub);
		o.set("nodesInflight", (int)earth.nodes_in_flight);
		o.set("nodesStuck", earth.stat.nodes_stuck);
		o.set("nodesFailed", earth.stat.nodes_failed);
		o.set("maxLevel", earth.stat.max_level);
		o.set("bulksBlocked", earth.stat.bulk_blocked);
		o.set("bulksInflight", (int)earth.bulks_in_flight);
		o.set("bulksStarted", earth.stat.bulks_started);
		// gpu ms per frame by section, averaged over the last second (-1
		// without the timer extension). total is their sum
		auto &g = ctx.gpu;
		o.set("gpuShadowMs", g.ok ? g.avg[gpu_shadow] : -1.0);
		o.set("gpuSceneMs", g.ok ? g.avg[gpu_scene] : -1.0);
		o.set("gpuOcclusionMs", g.ok ? g.avg[gpu_occlusion] : -1.0);
		o.set("gpuPostMs", g.ok ? g.avg[gpu_post] : -1.0);
		o.set("gpuMs", g.ok ? g.avg[0] + g.avg[1] + g.avg[2] + g.avg[3] : -1.0);
		o.set("accumSamples", ctx.accum.samples);
		o.set("accumMax", glamour_samples);
		return o;
	}
	// per-frame wall-clock averages since the last call, which resets them —
	// so one reader only (tools/loadprof.mjs via __test.frameTiming); getStats
	// is polled from several places and must stay free of side effects
	val takeFrameTiming() {
		val o = val::object();
		o.set("frameMs", acc_frames ? acc_frame_ms / acc_frames : 0.0);
		o.set("beginMs", acc_frames ? acc_begin_ms / acc_frames : 0.0);
		acc_begin_ms = acc_frame_ms = 0; acc_frames = 0;
		return o;
	}

	// what the last walk wanted and does not have: path, download state
	// (1 stub, 2 downloading), failures so far, distance from the eye (m),
	// resolution, and how long it has been wanted (ms). the load profiler
	// (tools/loadprof.mjs) reads this to say what a slow view is waiting on
	val getPendingNodes() {
		auto now = earth_core_t::ticksMs();
		val arr = val::array();
		int i = 0;
		for (auto &p : earth.pending_nodes) {
			val o = val::object();
			o.set("path", p.path);
			o.set("level", (int)p.path.size());
			o.set("state", p.state);
			o.set("fails", p.fails);
			o.set("dist", p.dist);
			o.set("mpt", (double)p.mpt);
			o.set("waitMs", now - p.wanted_ms);
			arr.set(i++, o);
		}
		return arr;
	}

	// the set of nodes the last walk actually drew, with the octant mask each
	// was drawn under. this is the direct output of lod selection + frustum
	// culling + eviction, so a golden capture of it is a far sharper
	// regression signal than pixels: it is text, it diffs readably, and it
	// is immune to gpu-dependent dxt decoding. sorted by path so the list is
	// stable across runs (drawn_nodes' order follows hash-map iteration)
	val getDrawnNodes() {
		struct row_t { std::string path; uint8_t mask; double dist, min_alt, max_alt; };
		std::vector<row_t> rows;
		rows.reserve(earth.drawn_nodes.size());
		for (auto &kv : earth.drawn_nodes) {
			auto &obb = kv.first->obb;
			// the obb's corners against the wgs84 ellipsoid: how far below
			// and above it the tile's geometry reaches (the horizon cull's
			// safety margin is measured from this)
			double lo = INFINITY, hi = -INFINITY;
			for (auto i = 0; i < 8; i++) {
				Vector3d c = obbCorner(obb, i);
				auto h = c.norm() - earth_core_t::ellipsoidRadiusAt(c);
				lo = fmin(lo, h); hi = fmax(hi, h);
			}
			rows.push_back({ kv.first->request.node_key().path(), kv.second,
				(obb.center - camera.eye).norm(), lo, hi });
		}
		std::sort(rows.begin(), rows.end(), [](const row_t &a, const row_t &b) { return a.path < b.path; });
		val arr = val::array();
		for (size_t i = 0; i < rows.size(); i++) {
			val o = val::object();
			o.set("path", rows[i].path);
			o.set("level", (int)rows[i].path.size());
			o.set("mask", (int)rows[i].mask);
			o.set("dist", rows[i].dist);
			o.set("minAlt", rows[i].min_alt);
			o.set("maxAlt", rows[i].max_alt);
			arr.set((int)i, o);
		}
		return arr;
	}

	// one frame; the host calls this from requestAnimationFrame. drawable
	// size follows the canvas backing store (host sets canvas.width/height)
	void frame(double dt_ms) {
		if (!earth.ready()) return;
		emscripten_webgl_make_context_current(gl);
		int w, h;
		emscripten_webgl_get_drawing_buffer_size(gl, &w, &h);
		if (w <= 0 || h <= 0) return;
		// terrain hug wants the finest tiles under the camera selected even
		// when the view frustum culls them (see earth_core ground column)
		earth.ground_column_on = terrain_follow && !camera.ortho && !camera.airplane;
		earth.ground_column_point = camera.eye;
		// the clear colour (the tunnel down the heading dims it to black: see tunnelSkyDark)
		auto dark = earth.tube.tunnelSkyDark(camera.eye);
		auto sky = earth.sky_rgb;
		if (dark > 0) {
			auto k = 1.0 - dark;
			sky = (int)((sky >> 16 & 0xff) * k) << 16 | (int)((sky >> 8 & 0xff) * k) << 8 | (int)((sky & 0xff) * k);
		}
		// the whole frame and its gl prologue, wall-clock: the engine's own
		// sections cover the walk, scheduling, eviction and draw submission,
		// and anything outside them (a clear that waits on the previous
		// frame's swap, say) is what this is for
		auto t0 = earth_core_t::ticksMs();
		gpuFrameStart(ctx, dt_ms);
		earth.sky_dark = dark; // the sky pass dims with it too
		// glamour mode: while nothing in the picture changes, every frame is
		// drawn through a slightly different pixel offset and, with an
		// aperture, from a slightly different point on the lens, and the
		// frames are averaged (renderFrameEnd). the walk cache already
		// knows whether the camera and the tree are as they were; a tile
		// arriving, or the drawn set changing, starts the average over.
		// sample 0 is the plain frame, so the picture never looks worse
		// than it would without the mode
		auto &a = ctx.accum;
		a.on = glamour && !a.failed;
		earth.glamour = {};
		earth.sun_soft = a.on ? glamour_soft : 0.0;
		if (a.on) {
			auto n = a.samples;
			if (n > 0 && n < glamour_samples) {
				earth.glamour.jitter_x = halton(n, 2) - 0.5;
				earth.glamour.jitter_y = halton(n, 3) - 0.5;
				// a point on the aperture disc, uniformly
				auto r = sqrt(halton(n, 5)) * glamour_aperture, th = 2.0 * M_PI * halton(n, 7);
				earth.glamour.lens_x = r * cos(th);
				earth.glamour.lens_y = r * sin(th);
				// the sun across its disc (soft shadows), and the shadow
				// map's box across a texel (an anti-aliased map)
				auto sr = sqrt(halton(n, 11)) * glamour_soft, sth = 2.0 * M_PI * halton(n, 13);
				earth.glamour.sun_x = sr * cos(sth);
				earth.glamour.sun_y = sr * sin(sth);
				earth.glamour.shadow_x = halton(n, 17) - 0.5;
				earth.glamour.shadow_y = halton(n, 19) - 0.5;
				a.ao_rotation = (float)(2.0 * M_PI * halton(n, 23));
			}
			if (n == 0) earth.lens_focus = fmax(1.0, earth.centerDistanceMesh(camera));
		}
		renderFrameBegin(ctx, w, h, sky);
		auto t1 = earth_core_t::ticksMs();
		earth.updateAndDraw(ctx, camera, w, h, dt_ms);
		if (a.on) {
			// anything that changed the picture: the average starts over
			auto drawn = (int)earth.drawn_nodes.size();
			if (!earth.walk_reused || earth.uploads_this_frame > 0
				|| earth.stat.nodes_loaded != glamour_loaded || drawn != glamour_drawn
				|| w != glamour_w || h != glamour_h)
				a.samples = 0;
			glamour_loaded = earth.stat.nodes_loaded; glamour_drawn = drawn;
			glamour_w = w; glamour_h = h;
			// enough: keep showing the average without adding to it
			a.hold = a.samples >= glamour_samples;
		}
		renderFrameEnd(ctx, earth.frame);
		auto t2 = earth_core_t::ticksMs();
		acc_begin_ms += t1 - t0; acc_frame_ms += t2 - t0; acc_frames++;
	}
	double acc_begin_ms = 0, acc_frame_ms = 0; int acc_frames = 0;

	// glamour mode's settings (see frame): on, the lens aperture (metres of
	// eye travel — 0 is a pinhole, supersampling only), and how many
	// samples to stop at
	bool glamour = false;
	double glamour_aperture = 0;
	double glamour_soft = 0.0047; // radians of sun disc: the real one, 0.27 degrees
	int glamour_samples = 256;
	int glamour_loaded = -1, glamour_drawn = -1, glamour_w = 0, glamour_h = 0;
	static double halton(int i, int base) {
		double f = 1, r = 0;
		for (i++; i > 0; i /= base) { f /= base; r += f * (i % base); }
		return r;
	}
	// soft_deg: the angular radius the sun's light comes from, which sets how
	// soft shadow edges are (the real sun is 0.27; more is an overcast-ish
	// look)
	// ambient occlusion, in real time and in glamour mode alike: on, and
	// its weight (1 is its natural one)
	void setOcclusion(bool on, double strength) {
		auto &acc = ctx.accum;
		acc.ao_on = on;
		acc.ao_strength = (float)fmax(0.0, strength);
		acc.samples = 0;
	}
	// the occlusion's resolution (1 full, 2 half) and taps per pixel
	void setOcclusionQuality(int scale, int taps) {
		ctx.accum.ao_scale = scale < 1 ? 1 : scale > 2 ? 2 : scale;
		ctx.accum.ao_taps = taps < 4 ? 4 : taps > 32 ? 32 : taps;
		ctx.accum.samples = 0;
	}
	void setGlamour(bool on, double aperture_m, int samples, double soft_deg) {
		auto soft = fmax(0.0, soft_deg) * M_PI / 180.0;
		if (on != glamour || aperture_m != glamour_aperture || soft != glamour_soft) ctx.accum.samples = 0;
		glamour = on;
		glamour_aperture = fmax(0.0, aperture_m);
		glamour_samples = samples < 1 ? 1 : samples;
		glamour_soft = soft;
	}
	void setShadowDebug(int mode) { ctx.shadow.debug = mode < 1 || mode > 3 ? 1 : mode; ctx.accum.samples = 0; }
	void setAoDebug(bool on) { ctx.accum.ao_debug = on; ctx.accum.samples = 0; }
	// sun shadows, and how dark the shade (0..1)
	void setShadows(bool on, double strength) {
		earth.shadows_on = on;
		earth.shadow_strength = fmin(1.0, fmax(0.0, strength));
		ctx.accum.samples = 0;
	}

	// pose in degrees/meters, the vocabulary of 2d maps. roll is the
	// airplane-frame bank angle (0 outside airplane mode) — not part of the
	// geodetic pose struct, reported here so hosts can persist it
	val getPose() {
		auto p = cameraToPose(camera, planetRadius());
		val o = val::object();
		o.set("lat", p.lat * 180.0 / M_PI);
		o.set("lon", p.lon * 180.0 / M_PI);
		o.set("alt", p.alt);
		o.set("heading", p.heading * 180.0 / M_PI);
		o.set("tilt", p.tilt * 180.0 / M_PI);
		o.set("fov", camera.fov * 180.0 / M_PI);
		double roll = camera.roll;
		if (camera.airplane) {
			auto up = camera.eye.normalized();
			Vector3d right = camera.direction.cross(up);
			if (right.norm() > 1e-9) {
				right.normalize();
				Vector3d level_up = right.cross(camera.direction).normalized();
				roll = atan2(camera.body_up.dot(right), camera.body_up.dot(level_up));
			}
		}
		o.set("roll", roll * 180.0 / M_PI);
		return o;
	}

	// bank the airplane frame to an absolute roll angle (degrees, 0 =
	// wings level); the setPose counterpart for the roll degree of freedom
	void setRoll(double deg) {
		if (!camera.airplane) { camera.roll = deg * M_PI / 180.0; return; }
		alignAirplaneUp(camera);
		camera.body_up = AngleAxisd(deg * M_PI / 180.0, camera.direction) * camera.body_up;
	}

	void setPose(double lat, double lon, double alt, double heading, double tilt) {
		geo_pose_t p;
		p.lat = lat * M_PI / 180.0;
		p.lon = lon * M_PI / 180.0;
		p.alt = alt;
		p.heading = heading * M_PI / 180.0;
		p.tilt = tilt * M_PI / 180.0;
		// a pose is only where the eye is and which way it looks. take just
		// that from poseToCamera's fresh camera_t and leave every other field
		// alone — ortho, roll, near cut, whatever comes next. (replacing the
		// whole struct and copying favourites back silently dropped each new
		// field until someone noticed: a map-click teleport lost ortho, the
		// solver's setPose lost the near cut)
		auto posed = poseToCamera(p, planetRadius(), camera.fov);
		camera.eye = posed.eye;
		camera.direction = posed.direction;
		if (camera.airplane) alignAirplaneUp(camera); // teleports land wings-level
		clampOrthoTilt(camera);
	}

	void setFov(double deg) {
		// 150: a pinhole projection stops meaning anything as the half-angle's
		// tangent runs away, and a lens that wide is a fisheye, which the
		// page's distortion parameter is for
		camera.fov = fmax(1.0, fmin(deg, 150.0)) * M_PI / 180.0;
	}

	// ignore the mesh closer than this many meters to the eye — see
	// camera_t::near_cut. drawing and every pick through the view honor it
	void setNearCut(double meters) { camera.near_cut = fmax(0.0, meters); }
	double getNearCut() { return camera.near_cut; }
	// where a ray through the view starts: at the eye, or past the cut
	Vector3d rayOrigin(const Vector3d &dir) { return camera.eye + dir * camera.near_cut; }

	// orthographic projection; on entry the view extent is initialized to
	// what the fov shows at the terrain distance, so the mode switch keeps
	// the apparent scale — from then on only zooms change it
	// the ortho half-extent in meters (0 in perspective). how much ground the
	// view spans is the scale hosts reason about — the follow camera sizes its
	// smoothing windows from it — and in a parallel projection nothing else
	// tells you: distance from the subject means nothing there
	double getOrthoExtent() { return camera.ortho ? camera.ortho_extent : 0.0; }

	void setOrtho(bool on) {
		camera.ortho = on;
		if (on)
			camera.ortho_extent = fmax(1.0,
				earth.centerDistanceMesh(camera) * tan(camera.fov / 2.0));
		clampOrthoTilt(camera);
	}

	// the miniature look (see dof_gl_t): a depth-of-field blur around the
	// crosshair distance. strength is the max blur radius as a fraction of
	// the view height, range the half-width of the sharp band as a fraction
	// of the focus distance at the default 45-degree fov (the engine scales
	// it with the fov so zooming keeps the look)
	void setMiniature(bool on, double strength, double range) {
		ctx.dof.on = on;
		ctx.dof.strength = (float)fmax(0.0, strength);
		ctx.dof.range_host = (float)fmax(0.01, range);
	}

	// airplane controls (tube flying): yaw/pitch/roll about the camera's own
	// axes, movement in the body frame, no horizon clamps
	void setAirplane(bool on) {
		camera.airplane = on;
		if (on) alignAirplaneUp(camera);
	}

	// terrain hug: ground-frame flight where "level" means a fixed height
	// above the mesh instead of a fixed sphere radius — cruising follows
	// hills and buildings; R/F changes the offset. the offset locks to the
	// current height above the mesh on the first frame that can measure it
	bool terrain_follow = false;
	double follow_height = NAN;
	void setTerrainFollow(bool on) {
		terrain_follow = on;
		follow_height = NAN;
	}
	// the held height above the mesh (or the radial gap to the tube wall),
	// meters; nan until the hug has locked. for the hud's readout
	double getFollowHeight() { return follow_height; }

	// ortho zoom: dolly along the boresight, which scales the derived view
	// extent by exactly 1/factor while the screen center stays put. leaves
	// the fov alone (it stays whatever perspective mode had), and altitude
	// tracks the zoom, so toggling back to perspective looks right
	void zoomOrtho(double factor) {
		if (!earth.ready() || !(factor > 0)) return;
		// the extent is the zoom; the dolly keeps the eye at a matching
		// distance so toggling back to perspective looks right
		camera.ortho_extent = fmax(1.0, camera.ortho_extent / factor);
		auto dist = earth.centerDistanceMesh(camera);
		auto new_dist = fmax(1.0, dist / factor);
		camera.eye += camera.direction * (dist - new_dist);
	}

	// ortho drag pan: grab-the-ground — translate the camera, holding
	// altitude, so the terrain under the pointer follows it. deltas in css
	// pixels of a viewport viewport_h pixels high. horizontal drags map to
	// screen-right meters directly; vertical drags divide by sin(tilt),
	// the foreshortening of ground distance in an oblique view
	void panOrtho(double dx_px, double dy_px, double viewport_h) {
		if (!earth.ready() || viewport_h <= 0) return;
		auto half_extent = camera.ortho_extent > 0 ? camera.ortho_extent
			: fmax(1.0, earth.centerDistanceMesh(camera) * tan(camera.fov / 2.0));
		auto mpp = 2.0 * half_extent / viewport_h; // meters per pixel
		auto up = camera.eye.normalized();
		Vector3d sideways = camera.direction.cross(up);
		if (sideways.norm() < 1e-9) return; // looking straight down the axis
		sideways.normalize();
		Vector3d horizontal = up.cross(sideways).normalized();
		auto sin_tilt = fmax(0.05, fabs(camera.direction.dot(up)));
		Vector3d new_eye = camera.eye - sideways * (dx_px * mpp)
			+ horizontal * (dy_px * mpp / sin_tilt);
		camera.eye = new_eye.normalized() * camera.eye.norm(); // hold altitude
	}

	// revolve the camera around whatever is at the center of the screen
	// (raycast against the drawn terrain, sphere fallback). heading turns
	// about the pivot's local up (positive increases heading); tilt swings
	// about the horizontal screen-right axis through the pivot (positive
	// tilts toward the horizon, clamped by the tilt limits)
	void orbit(double heading_deg, double tilt_deg) {
		if (!earth.ready()) return;
		Vector3d pivot;
		if (!earth.raycast(rayOrigin(camera.direction), camera.direction, pivot)) return;
		if (heading_deg != 0) orbitCamera(camera, pivot, -heading_deg * M_PI / 180.0);
		if (tilt_deg != 0) orbitCameraTilt(camera, pivot, tilt_deg * M_PI / 180.0);
	}

	// what the camera is looking at, in degrees/meters; null when the view
	// hits no loaded terrain (no fallback — see earth_core::raycast). dist
	// is meters from the eye — both for the pick debug overlay and tests
	val pickCenter() {
		Vector3d hit;
		if (!earth.ready()) return val::null();
		if (earth.raycast(rayOrigin(camera.direction), camera.direction, hit) == earth_core_t::raycast_miss)
			return val::null();
		return hitVal(hit);
	}

	// the ray through a point of the viewport, in normalized device
	// coordinates (-1..1, +y up), with the basis lookAt derives (right =
	// direction x up, view-up = right x direction). in ortho the rays are
	// parallel, and start well behind the eye's plane: the parallel beam
	// draws what is behind it too (see the ortho clip range)
	bool viewportRay(double nx, double ny, Vector3d &origin, Vector3d &dir) {
		int w, h;
		emscripten_webgl_get_drawing_buffer_size(gl, &w, &h);
		if (w <= 0 || h <= 0) return false;
		Vector3d world_up = AngleAxisd(camera.roll, camera.direction)
			* camera.eye.normalized();
		Vector3d right = camera.direction.cross(world_up);
		if (right.norm() < 1e-9) return false; // looking straight down the axis
		right.normalize();
		Vector3d up = right.cross(camera.direction).normalized();
		auto aspect = (double)w / h;
		if (camera.ortho) {
			auto e = camera.ortho_extent;
			dir = camera.direction;
			origin = camera.eye + right * (nx * e * aspect) + up * (ny * e)
				- dir * (20000.0 + 2.0 * e * sqrt(1.0 + aspect * aspect));
			return true;
		}
		auto t = tan(camera.fov / 2.0);
		dir = (camera.direction + right * (nx * t * aspect) + up * (ny * t)).normalized();
		origin = rayOrigin(dir);
		return true;
	}
	// a hit as the host reads it: spherical lat/lon/alt, so the host can
	// rebuild the exact ecef point as geoUp(lat,lon)*(R+alt), and meters
	// from the eye
	val hitVal(const Vector3d &hit) {
		auto r = hit.norm();
		val o = val::object();
		o.set("lat", asin(hit.z() / r) * 180.0 / M_PI);
		o.set("lon", atan2(hit.y(), hit.x()) * 180.0 / M_PI);
		o.set("alt", r - planetRadius());
		o.set("dist", (hit - camera.eye).norm());
		return o;
	}

	// the pick through a point of the viewport (ndc), perspective only: the
	// host's point-pair alignment is a pinhole fit, and neither a parallel
	// projection nor the rolled tube's warp is one
	val pickNdc(double nx, double ny) {
		if (camera.ortho) return val::null();
		return pickAt(nx, ny);
	}
	// the same in either projection (the pointer's readout); not in the tube
	val pickAt(double nx, double ny) {
		if (!earth.ready() || earth.tube.on) return val::null();
		Vector3d o, dir, hit;
		if (!viewportRay(nx, ny, o, dir)) return val::null();
		if (earth.raycast(o, dir, hit) == earth_core_t::raycast_miss) return val::null();
		return hitVal(hit);
	}

	// the drawn mesh's altitude under a lat/lon (degrees), by a ray straight
	// down from above every summit. no resolution gate, unlike
	// groundRadiusUnder: a far label sits on the coarse mesh drawn there.
	// nan when nothing drawn is under it
	double groundAlt(double lat, double lon) {
		if (!earth.ready()) return NAN;
		Vector3d up = geoUp(lat * M_PI / 180.0, lon * M_PI / 180.0);
		Vector3d hit;
		if (earth.raycast(up * (planetRadius() + 10000.0), -up, hit) == earth_core_t::raycast_miss)
			return NAN;
		return hit.norm() - planetRadius();
	}
	// whether the drawn mesh stands between a point (degrees, meters) and the
	// camera: toward the eye, or in ortho back along the boresight as far as
	// the eye's plane
	bool occluded(double lat, double lon, double alt) {
		if (!earth.ready()) return false;
		Vector3d p = geoUp(lat * M_PI / 180.0, lon * M_PI / 180.0) * (planetRadius() + alt);
		Vector3d dir = -camera.direction;
		double limit = (p - camera.eye).dot(camera.direction);
		if (!camera.ortho) {
			dir = camera.eye - p;
			limit = dir.norm();
			dir /= limit;
		}
		Vector3d hit;
		if (!(limit > 0) || earth.raycast(p, dir, hit) == earth_core_t::raycast_miss) return false;
		return (hit - p).norm() < limit;
	}

	// built-in flying controls; the host translates its pointer/keyboard
	// events into this (yaw/pitch in radians for this frame). view_frame
	// switches forward/back and raise/lower from ground-frame cruise/pedestal
	// to view-frame dolly/boom; gain is the host's sticky speed multiplier
	void fly(double yaw, double pitch, double roll,
			bool forward, bool back, bool left, bool right,
			bool raise, bool lower, bool slow, bool view_frame, double gain, double dt_ms) {
		if (!earth.ready()) return;
		camera_input_t in;
		in.yaw = yaw;
		in.pitch = pitch;
		in.roll = roll;
		in.forward = forward;
		in.back = back;
		in.left = left;
		in.right = right;
		in.raise = raise;
		in.lower = lower;
		in.slow = slow;
		in.view_frame = view_frame;
		in.speed_gain = gain;
		in.dt_ms = dt_ms;
		auto hugging = terrain_follow && !camera.airplane && !camera.ortho;
		// tube hug: the same G, but the camera lives in the rolled
		// cylinder's coordinates — "down" is outward along its radial, and
		// the held height is the radial gap to the wall (tube flying is
		// airplane-frame, so the two hug variants never overlap). movement
		// and roll belong to the cylindrical walker below; the airplane
		// branch only turns the head. the tunnel is not this: it flies
		// ground-frame, and its hug is the ordinary one over the unrolled
		// ground, which the roll leaves in place at the tube's bottom
		auto tube_hugging = terrain_follow && earth.tube.on && !earth.tube.body && camera.airplane;
		// until the gap locks (wall below measurable), tube G flies as a
		// plain airplane — never strand the camera unable to move
		auto tube_locked = tube_hugging && !isnan(follow_height);
		if (hugging && !isnan(follow_height))
			in.altitude_override = fmax(5.0, follow_height); // speed from true height
		auto in2 = in;
		if (tube_locked) {
			in2.forward = in2.back = in2.left = in2.right = false;
			in2.raise = in2.lower = false;
			in2.roll = 0;
		}
		auto r_before = camera.eye.norm();
		applyCameraInput(camera, in2, planetRadius());
		if (hugging) {
			// radial movement (pedestal, view-frame boom) adjusts the offset;
			// cruise then holds it over whatever the mesh does below
			follow_height += camera.eye.norm() - r_before;
			auto g = earth.groundRadiusUnder(camera.eye);
			if (g > 0) {
				if (isnan(follow_height)) follow_height = camera.eye.norm() - g;
				// in the tunnel the hug keeps you inside: the held height
				// stops a couple of meters under the roof (and the ease
				// brings you down into it if you were above). the floor's
				// two meters win where the two meet
				double ceiling;
				if (earth.tube.tunnelCeilingRadius(ceiling))
					follow_height = fmin(follow_height, ceiling - 2.0 - g);
				follow_height = fmax(2.0, follow_height);
				// ease onto the target height so rooftop edges read as a
				// glide, not a bounce
				auto k = 1.0 - exp(-dt_ms / 250.0);
				auto r = camera.eye.norm();
				camera.eye = camera.eye.normalized() * (r + (g + follow_height - r) * k);
			}
		}
		if (tube_hugging) {
			auto c = earth.tube.tubeCyl(camera.eye);
			double rho_wall;
			if (!tube_locked) {
				// the gap locks to the current height above the wall on the
				// first frame that can measure it; the walker takes over
				// next frame
				if (earth.tube.tubeWallRho(c.x, c.theta, rho_wall))
					follow_height = fmax(2.0, rho_wall - c.rho);
			} else {
				// ground-frame cruise, transposed: forward/strafe slide along
				// the wall (the view projected onto the axial+circumferential
				// tangent plane), R/F changes the held gap. speed from the
				// gap, the true distance to what you're skimming
				auto zoom_scale = tan(camera.fov / 2.0) / tan(0.125 * M_PI);
				auto speed = fmax(5.0, follow_height * zoom_scale);
				auto mag = speed * (in.dt_ms / 1000.0) * (in.slow ? 0.1 : 1.0) * in.speed_gain;
				auto fwd = (in.forward ? 1.0 : 0.0) - (in.back ? 1.0 : 0.0);
				auto vert = (in.raise ? 1.0 : 0.0) - (in.lower ? 1.0 : 0.0);
				auto lat = (in.right ? 1.0 : 0.0) - (in.left ? 1.0 : 0.0);
				Vector3d up = -c.radial; // cylinder up: toward the axis
				Vector3d sideways = camera.direction.cross(up);
				// looking straight at the wall or the axis: any horizontal
				// will do, take the axial one
				if (sideways.norm() < 1e-9) sideways = earth.tube.axis;
				sideways.normalize();
				Vector3d horizontal = up.cross(sideways).normalized();
				Vector3d step = (fwd * horizontal + lat * sideways) * mag;
				// advance the cylindrical coordinates by the step's tangent
				// components; the angle moves by arc length over the radius
				// kept inside: the walk stops at the tube's mouths
				auto x_max = fmax(0.0, earth.tube.half_len - 2.0);
				auto x = fmax(-x_max, fmin(x_max, c.x + step.dot(earth.tube.axis)));
				Vector3d tangential = earth.tube.axis.cross(c.radial);
				auto theta = c.theta + step.dot(tangential) / fmax(1.0, c.rho);
				follow_height = fmax(2.0, follow_height + vert * mag);
				// glue: remeasure the wall under the new footprint and ease
				// onto rho = wall - gap, so rooftop edges read as a glide,
				// not a bounce. no measurement -> hold the current radius
				auto k = 1.0 - exp(-dt_ms / 250.0);
				auto rho = c.rho;
				if (earth.tube.tubeWallRho(x, theta, rho_wall))
					rho += (fmax(1.0, rho_wall - follow_height) - rho) * k;
				camera.eye = earth.tube.tubeCylPoint(x, theta, rho);
				// parallel transport: the frame turns with the angle it
				// traveled, so a horizontal gaze stays horizontal all the
				// way around the loop (walking the full circumference is one
				// 2*pi rotation about the axis, as it should be)
				AngleAxisd turn(theta - c.theta, earth.tube.axis);
				camera.direction = (turn * camera.direction).normalized();
				camera.body_up = (turn * camera.body_up).normalized();
				// level to the cylinder: up is inward radial, eased so
				// engaging G mid-bank rolls level instead of snapping (the
				// hug owns the roll axis). the blend only degenerates with
				// body up pointing straight at the wall; skip that frame
				// rather than normalize a near-zero vector
				Vector3d radial_new = earth.tube.tubeCyl(camera.eye).radial;
				Vector3d bu = camera.body_up - (radial_new + camera.body_up) * k;
				if (bu.norm() > 1e-6) camera.body_up = bu.normalized();
			}
		}
	}
};

// one view per page for now: the decode pools and request maps in
// rocktree_util.h are process-wide singletons
static EarthView *the_view = nullptr;

EarthView *createView(std::string canvas_selector, val fetch_fn) {
	if (the_view) {
		fprintf(stderr, "createView: only one view per page is supported\n");
		abort();
	}
	if (!fetch_fn.isUndefined() && !fetch_fn.isNull()) {
		js_fetcher.fn = fetch_fn;
		earth_fetcher = &js_fetcher;
	} // else the built-in direct fetcher is used
	the_view = new EarthView();
	the_view->init(canvas_selector);
	return the_view;
}

void deliverFetch(int i, bool ok, val bytes) {
	js_fetcher.deliver(i, ok, bytes);
}

// 1 = being looked up in the tile cache, 2 = on the network (see
// rocktree_types.h fetch_phase)
void noteFetchPhase(int i, int phase) {
	js_fetcher.notePhase(i, phase);
}

// call before createView: msaa is a context attribute
void setAntialias(bool on) { g_antialias = on; }
// per-tile decode timing to the console (?timing). off by default: it is a
// line per node, and a settling view decodes hundreds of them
void setLogTiming(bool on) { g_log_timing = on; }

// pretend the gpu lacks s3tc (jpg textures); call before createView
void forceJpgTextures() {
	texture_s3tc_supported = false;
}

EMSCRIPTEN_BINDINGS(earth) {
	emscripten::class_<EarthView>("EarthView")
		.function("frame", &EarthView::frame)
		.function("ready", &EarthView::ready)
		.function("getPose", &EarthView::getPose)
		.function("setPose", &EarthView::setPose)
		.function("setRoll", &EarthView::setRoll)
		.function("getTubePose", &EarthView::getTubePose)
		.function("setFov", &EarthView::setFov)
		.function("setNearCut", &EarthView::setNearCut)
		.function("getNearCut", &EarthView::getNearCut)
		.function("setOrtho", &EarthView::setOrtho)
		.function("setMiniature", &EarthView::setMiniature)
		.function("getOrthoExtent", &EarthView::getOrthoExtent)
		.function("setAirplane", &EarthView::setAirplane)
		.function("setTerrainFollow", &EarthView::setTerrainFollow)
		.function("getFollowHeight", &EarthView::getFollowHeight)
		.function("orbit", &EarthView::orbit)
		.function("zoomOrtho", &EarthView::zoomOrtho)
		.function("panOrtho", &EarthView::panOrtho)
		.function("pickCenter", &EarthView::pickCenter)
		.function("pickNdc", &EarthView::pickNdc)
		.function("pickAt", &EarthView::pickAt)
		.function("groundAlt", &EarthView::groundAlt)
		.function("occluded", &EarthView::occluded)
		.function("planetRadius", &EarthView::planetRadius)
		.function("setTubeRect", &EarthView::setTubeRect)
		.function("setTubeEnabled", &EarthView::setTubeEnabled)
		.function("lockTubeGround", &EarthView::lockTubeGround)
		.function("setTubeCurl", &EarthView::setTubeCurl)
		.function("bodyBuffer", &EarthView::bodyBuffer)
		.function("bodyCommit", &EarthView::bodyCommit)
		.function("bodyReady", &EarthView::bodyReady)
		.function("setTubeBody", &EarthView::setTubeBody)
		.function("setTunnel", &EarthView::setTunnel)
		.function("setTunnelCircumference", &EarthView::setTunnelCircumference)
		.function("setTunnelAcross", &EarthView::setTunnelAcross)
		.function("setTunnelLag", &EarthView::setTunnelLag)
		.function("setTunnelLength", &EarthView::setTunnelLength)
		.function("getTunnelInfo", &EarthView::getTunnelInfo)
		.function("getTubeInfo", &EarthView::getTubeInfo)
		.function("setExportRect", &EarthView::setExportRect)
		.function("clearExportRect", &EarthView::clearExportRect)
		.function("getExportInfo", &EarthView::getExportInfo)
		.function("getExportRelief", &EarthView::getExportRelief)
		.function("getExportSoup", &EarthView::getExportSoup)
		.function("startStl", &EarthView::startStl)
		.function("cancelStl", &EarthView::cancelStl)
		.function("getStlStatus", &EarthView::getStlStatus)
		.function("takeStl", &EarthView::takeStl)
		.function("clearStl", &EarthView::clearStl)
		.function("setPath", &EarthView::setPath)
		.function("clearPath", &EarthView::clearPath)
		.function("setPathCursorIndex", &EarthView::setPathCursorIndex)
		.function("clearPathCursor", &EarthView::clearPathCursor)
		.function("setPathStyle", &EarthView::setPathStyle)
		.function("getPathGroundAlt", &EarthView::getPathGroundAlt)
		.function("setSun", &EarthView::setSun)
		.function("setAtmosphere", &EarthView::setAtmosphere)
		.function("setGlamour", &EarthView::setGlamour)
		.function("setOcclusion", &EarthView::setOcclusion)
		.function("setOcclusionQuality", &EarthView::setOcclusionQuality)
		.function("setShadows", &EarthView::setShadows)
		.function("setShadowDebug", &EarthView::setShadowDebug)
		.function("setAoDebug", &EarthView::setAoDebug)
		.function("setDebugLod", &EarthView::setDebugLod)
		.function("setLodScale", &EarthView::setLodScale)
		.function("getLodScale", &EarthView::getLodScale)
		.function("setMipmaps", &EarthView::setMipmaps)
		.function("setClay", &EarthView::setClay)
		.function("getStats", &EarthView::getStats)
		.function("takeFrameTiming", &EarthView::takeFrameTiming)
		.function("getDrawnNodes", &EarthView::getDrawnNodes)
		.function("getPendingNodes", &EarthView::getPendingNodes)
		.function("fly", &EarthView::fly);
	emscripten::function("createView", &createView, emscripten::allow_raw_pointers());
	emscripten::function("deliverFetch", &deliverFetch);
	emscripten::function("noteFetchPhase", &noteFetchPhase);
	emscripten::function("forceJpgTextures", &forceJpgTextures);
	emscripten::function("setAntialias", &setAntialias);
	emscripten::function("setLogTiming", &setLogTiming);
}
