// SPDX-License-Identifier: Apache-2.0
// GNM performance capture (ADR-2632).
//
// Google GNM's own prediction models (GMR: image -> GNM identity, PCA expression, joint rotations
// and translation) run outside Gamut, in tools/anatomy/face_capture/gnm_capture.py, which writes a
// "gamut.gnm_capture" track: a JSON header line, then one JSON line per input frame. Gamut never
// links TensorFlow, LiteRT or GNM's Python stack; it reads those lines, from a file or streamed
// from the sidecar's stdout (CaptureLineReader), and solves them here into animation every part
// of the engine already plays:
//
//   - GNM HEAD PCA expression -> the 68 FACS shapes (facs_from_pca, warm-started per frame);
//   - FACS -> the 52 ARKit channels (arkit_from_facs) for MIMIC bodies, Live Link rigs and glTF;
//   - the eye joints -> the eight eyeLook channels (eye_look_from_rotations), excluded from the
//     skin fit so gaze is never applied twice;
//   - the neck and head joints -> head rotations relative to a calibrated neutral;
//   - identity -> one consensus identity for the take (the per-coefficient median over tracked
//     frames), since identity is a property of the performer, not of a frame;
//   - One Euro filtering of every channel, and tracking loss: the last pose is held for
//     `hold_seconds`, then eased to neutral over `fade_seconds`.
#pragma once
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/gnm_head.hpp"
#include "gamut/anatomy/live_face.hpp"
#include "gamut/core/math.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::anatomy::gnm {

inline constexpr std::string_view kCaptureFormat = "gamut.gnm_capture";
inline constexpr int kCaptureVersion = 1;

enum class CaptureExpressionSpace : std::uint8_t {
    Pca,  // GNM HEAD's 383 localised PCA expressions (what GMR predicts)
    Facs, // the 68 FACS shapes (expression_names() order)
};

struct CaptureHeader {
    std::string source{"gmr"};  // the provider ("gmr", "landmark_fit", ...)
    std::string model;          // the provider's model name
    double fps{30.0};
    int width{0}, height{0};    // source image size in pixels (0 = unknown)
    CaptureExpressionSpace expression_space{CaptureExpressionSpace::Pca};
};

struct CaptureFrame {
    std::int64_t frame{0};
    double time{0};          // seconds from the start of the take
    bool tracked{false};     // false: the provider lost the face; the other fields are empty
    std::vector<float> identity;   // GNM HEAD identity order (identity_to_head_variant)
    std::vector<float> expression; // kPcaExpressionCount or kExpressionCount (header space)
    std::array<math::Vec3, kJointCount> rotation{}; // axis-angle, as Params::rotation
    math::Vec3 translation{};      // the provider's camera-space root translation (metres)
    std::optional<float> confidence; // only when the provider reports one
};

struct CaptureTrack {
    CaptureHeader header;
    std::vector<CaptureFrame> frames;
};

struct CaptureParse {
    std::optional<CaptureTrack> track;
    std::string error;    // why parsing failed (or stopped)
    std::size_t line{0};  // 1-based line of the error
};
// Parses a whole track. Frames must arrive in ascending time; a malformed frame line fails the
// parse with its line number (tracks are data, so nothing is guessed).
[[nodiscard]] CaptureParse parse_capture_track(std::string_view text);
[[nodiscard]] std::string write_capture_track(const CaptureTrack& track);

// Incremental reader for a track arriving in chunks (a sidecar's stdout): feed() whatever bytes
// arrived, then take the frames completed so far. Partial lines wait for the rest.
class CaptureLineReader {
public:
    // Returns false once the stream is malformed (error() says why); later feeds are ignored.
    bool feed(std::string_view bytes);
    [[nodiscard]] const std::optional<CaptureHeader>& header() const noexcept { return header_; }
    [[nodiscard]] std::vector<CaptureFrame> take_frames();
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    [[nodiscard]] std::size_t lines() const noexcept { return lines_; }

private:
    bool line(std::string_view text);
    std::string pending_;
    std::optional<CaptureHeader> header_;
    std::vector<CaptureFrame> frames_;
    std::string error_;
    std::size_t lines_{0};
    double last_time_{-1e300};
};

// ---- Solving -------------------------------------------------------------------------------

enum class CaptureState : std::uint8_t {
    Tracked, // solved from this frame
    Held,    // tracking lost: the last tracked pose, held
    Fading,  // tracking lost for longer: easing to neutral
    Neutral, // nothing tracked yet, or lost for longer than hold + fade
};

// How a PCA expression becomes FACS weights (ADR-2633). Mapper: GNM's learned expression mapper
// (facs_from_pca_mapper), Google's own conversion. Fit: the bounded least-squares fit on skin
// distance (facs_from_pca), warm-started per frame.
enum class PcaToFacs : std::uint8_t { Mapper, Fit };

struct CaptureSolveOptions {
    PcaToFacs pca_to_facs{PcaToFacs::Mapper};
    bool smooth{true};
    capture::OneEuroOptions smoothing{1.2f, 0.6f, 1.0f}; // on FACS, ARKit and rotation channels
    float hold_seconds{0.25f};
    float fade_seconds{0.5f};
    int facs_iterations{64};
    // Head rotations are reported relative to this neutral (axis-angle of the provider's head
    // joint when the performer faces the camera). By default the median head rotation of the
    // first `calibration_frames` tracked frames is used.
    std::optional<math::Vec3> neutral_head;
    std::optional<math::Vec3> neutral_neck;
    int calibration_frames{10};
};

struct SolvedFrame {
    double time{0};
    CaptureState state{CaptureState::Neutral};
    std::vector<float> facs;  // kExpressionCount
    std::vector<float> arkit; // anatomy::expression_names().size()
    math::Quat neck{};        // relative to the calibrated neutral
    math::Quat head{};
    math::Vec3 left_eye{}, right_eye{}; // the eye joints' axis-angle turns, as captured
    double facs_residual_m{0};  // RMS skin distance, PCA expression vs FACS fit (tracked frames)
    double arkit_residual_m{0}; // RMS skin distance, FACS vs the ARKit recipe fit
};

struct CaptureStats {
    std::size_t frames{0}, tracked{0}, held{0}, fading{0}, neutral{0};
    double mean_facs_residual_m{0}, max_facs_residual_m{0};
    double mean_arkit_residual_m{0}, max_arkit_residual_m{0};
    // Jitter: the RMS second difference of the ARKit channels per tracked frame triple, before and
    // after smoothing (weight units per frame^2). Only meaningful on a real take.
    double jitter_raw{0}, jitter_smoothed{0};
    double identity_spread{0}; // mean median-absolute-deviation of identity over tracked frames
    double solve_ms_per_frame{0};
};

struct SolvedCapture {
    std::vector<SolvedFrame> frames;
    std::vector<float> identity; // consensus, Gamut identity order (kIdentityCount), empty if none
    math::Vec3 neutral_head{}, neutral_neck{};
    CaptureStats stats;
};

// Frame-at-a-time solver shared by solve_capture() and live streams: push frames in time order.
class CaptureSolver {
public:
    explicit CaptureSolver(const CaptureSolveOptions& options = {});
    // Head/neck neutral to use from now on (e.g. a calibration pose captured in the Studio).
    void calibrate(math::Vec3 neutral_neck, math::Vec3 neutral_head);
    [[nodiscard]] bool calibrated() const noexcept { return calibrated_; }
    [[nodiscard]] math::Vec3 neutral_head() const noexcept { return neutral_head_; }
    [[nodiscard]] math::Vec3 neutral_neck() const noexcept { return neutral_neck_; }
    SolvedFrame push(const CaptureFrame& frame, CaptureExpressionSpace space = CaptureExpressionSpace::Pca);
    void reset();

private:
    CaptureSolveOptions o_;
    bool calibrated_{false};
    math::Vec3 neutral_head_{}, neutral_neck_{};
    std::vector<math::Vec3> calib_head_, calib_neck_;
    std::vector<float> warm_facs_, warm_arkit_;
    std::optional<SolvedFrame> last_tracked_;
    double last_tracked_time_{0};
    double last_time_{0};
    bool have_time_{false};
    std::vector<capture::OneEuroFilter> facs_f_, arkit_f_;
    std::vector<capture::OneEuroFilter> rot_f_;
    math::Quat prev_neck_{}, prev_head_{};
};

[[nodiscard]] SolvedCapture solve_capture(const CaptureTrack& track, const CaptureSolveOptions& options = {});

// The solved ARKit channels as a face track for add_face() (MIMIC bodies, glTF export). Every
// channel is present; format "gnm_capture".
[[nodiscard]] capture::FaceTrack face_track(const SolvedCapture& solved);

// The consensus identity in GNM HEAD order -> Gamut order, median per coefficient over tracked
// frames (empty when none tracked). `spread` receives the mean median absolute deviation.
[[nodiscard]] std::vector<float> consensus_identity(const CaptureTrack& track, double* spread = nullptr);

} // namespace gamut::anatomy::gnm
