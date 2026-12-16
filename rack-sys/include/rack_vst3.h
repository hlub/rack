#ifndef RACK_VST3_H
#define RACK_VST3_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

// Opaque types
typedef struct RackVST3Scanner RackVST3Scanner;
typedef struct RackVST3Plugin RackVST3Plugin;
typedef struct RackVST3Gui RackVST3Gui;

// Plugin type enum
typedef enum {
    RACK_VST3_TYPE_EFFECT = 0,
    RACK_VST3_TYPE_INSTRUMENT = 1,
    RACK_VST3_TYPE_ANALYZER = 2,
    RACK_VST3_TYPE_SPATIAL = 3,
    RACK_VST3_TYPE_OTHER = 4,
} RackVST3PluginType;

// Plugin info struct (passed to Rust)
typedef struct {
    char name[256];
    char manufacturer[256];
    char path[1024];
    char unique_id[64];  // VST3 uses UID (16 bytes as hex string)
    uint32_t version;
    RackVST3PluginType plugin_type;
    char category[128];  // VST3 subcategories (e.g., "Fx|Reverb")
} RackVST3PluginInfo;

// Error codes (0 = success, negative = error)
#define RACK_VST3_OK 0
#define RACK_VST3_ERROR_GENERIC -1
#define RACK_VST3_ERROR_NOT_FOUND -2
#define RACK_VST3_ERROR_INVALID_PARAM -3
#define RACK_VST3_ERROR_NOT_INITIALIZED -4
#define RACK_VST3_ERROR_LOAD_FAILED -5
#define RACK_VST3_ERROR_NOT_SUPPORTED -6  // Feature not supported by this plugin
// One or more MIDI events passed to rack_vst3_plugin_send_midi were dropped
// because the plugin's input event queue was already full (see that
// function's own doc comment for the exact capacity and which events were
// actually delivered before the drop).
#define RACK_VST3_ERROR_EVENT_QUEUE_FULL -7

// A non-error outcome of rack_vst3_plugin_refresh_parameter_titles: the
// plugin's parameter ids changed, so nothing was refreshed.
#define RACK_VST3_PARAMETER_IDS_CHANGED 1

// ============================================================================
// Scanner API
// ============================================================================

// Create a new scanner
// Returns NULL if allocation fails
RackVST3Scanner* rack_vst3_scanner_new(void);

// Free scanner
void rack_vst3_scanner_free(RackVST3Scanner* scanner);

// Add a search path for VST3 plugins
// Returns 0 on success, negative error code on failure
int rack_vst3_scanner_add_path(RackVST3Scanner* scanner, const char* path);

// Add system default VST3 search paths
// Returns 0 on success, negative error code on failure
int rack_vst3_scanner_add_default_paths(RackVST3Scanner* scanner);

// Scan for plugins
// Returns number of plugins found (or would be found), or negative error code
//
// Two-pass usage pattern (recommended):
//   1. count = rack_vst3_scanner_scan(scanner, NULL, 0);  // Get total count
//   2. rack_vst3_scanner_scan(scanner, array, count);     // Fill array
//
// If plugins is NULL: Only counts plugins, does not extract details
// If plugins is not NULL: Fills array up to max_plugins
//
// IMPORTANT: Return value may exceed max_plugins if more plugins exist.
//            Compare return value with max_plugins to detect truncation.
//
// plugins: output array (allocated by caller), or NULL to get count only
// max_plugins: size of output array (ignored if plugins is NULL)
int rack_vst3_scanner_scan(RackVST3Scanner* scanner, RackVST3PluginInfo* plugins, size_t max_plugins);

// ============================================================================
// Plugin Instance API
// ============================================================================

// Create a new plugin instance from path and UID
// path: path to .vst3 bundle/folder
// uid: plugin UID (from scan result)
// Returns plugin instance or NULL on error
RackVST3Plugin* rack_vst3_plugin_new(const char* path, const char* uid);

// Free plugin instance
void rack_vst3_plugin_free(RackVST3Plugin* plugin);

// ----------------------------------------------------------------------------
// The two halves of an instance
//
// An initialized instance may be used as two halves at once: a processor half
// on the audio thread and a controller half on the thread that created the
// instance. Each function below belongs to one of three groups, and only the
// processor group may run concurrently with the controller group:
//
// - Processor half: rack_vst3_plugin_process, rack_vst3_plugin_process_multi_bus,
//   rack_vst3_plugin_send_midi, rack_vst3_plugin_queue_parameter_change,
//   rack_vst3_plugin_queue_parameter_change_stamped,
//   rack_vst3_plugin_set_transport, rack_vst3_plugin_release_processor. They
//   touch only the processing state, the facts fixed at initialization and, for
//   process and the stamped queue, the hand-off part (below).
// - Controller half: rack_vst3_plugin_parameter_count, _parameter_info,
//   _get_parameter, _controller_set_parameter, _parameter_string_by_value,
//   _parameter_plain_value, _parameter_value_by_string,
//   _parameter_normalized_from_plain, _get_preset_count, _get_preset_info,
//   _get_midi_pc_param_id, the bus counts and bus info, _emits_midi,
//   _read_state_while_processing, _take_restart_flags, _take_value_changes,
//   _take_edits, _begin_host_write, _refresh_parameter_titles,
//   _discarded_messages and rack_vst3_plugin_release_controller. They call only
//   the edit controller and read the facts fixed at initialization;
//   _begin_host_write, _take_value_changes and _take_edits also touch the
//   hand-off part (below). _controller_set_parameter does not: only
//   _begin_host_write notes a host write.
// - The whole instance, never while it is split: _initialize, _reset,
//   _set_parameter, _set_parameter_by_id (each writes the processor's queue
//   from the caller's thread), _load_preset, _read_state, the state writes, and
//   _get_latency_samples (an IAudioProcessor UI-thread call).
// - Either: rack_vst3_plugin_is_initialized, _get_input_channels,
//   _get_output_channels, which read fixed facts, and
//   rack_vst3_plugin_value_changes_pending, which reads atomics alone.
//
// A split instance is released half by half instead of freed. The processor
// half is released first (one atomic store, no plugin call, so it may happen
// on the audio thread); the controller half's release then frees the
// instance. A controller half released while its processor half is still
// held cannot free what the processor may still be using: the instance is
// leaked and counted instead.
// ----------------------------------------------------------------------------

// Record that the processor half let go. One atomic release store: no plugin
// call, no free, wait-free. NULL is a no-op.
void rack_vst3_plugin_release_processor(RackVST3Plugin* plugin);

// Record that the controller half let go, and free the instance if the
// processor half already had (on the caller's thread, which must be the
// controller half's). Returns 1 when the instance was freed, 0 when the
// processor half was still held and the instance was leaked and counted
// (rack_vst3_leaked_instance_count). NULL returns 0.
int rack_vst3_plugin_release_controller(RackVST3Plugin* plugin);

// Instances created by rack_vst3_plugin_new and not yet freed, process-wide.
uint64_t rack_vst3_live_instance_count(void);

// Instances leaked by rack_vst3_plugin_release_controller, process-wide.
uint64_t rack_vst3_leaked_instance_count(void);

// Initialize plugin
//
// If initial_state is non-NULL, it is applied via IComponent::setState in
// "Setup" state (after setupProcessing, before setActive), which is the
// correct VST3 lifecycle window for state restoration.  Pass NULL / 0 for
// a normal initialization with the plugin's default state.
//
// Either way, a separate edit controller is then told the component's state as
// it is (IEditController::setComponentState, then its own part of the blob),
// so rack_vst3_plugin_get_parameter reports what the component uses and not
// the controller's declared defaults.
//
// State blob format: [uint32_t component_size | component bytes | controller bytes]
//
// process_mode selects ProcessSetup::processMode, which the VST3
// specification lets a plugin trade CPU for quality on when a host reports an
// offline render:
//   0 = Vst::kRealtime, 1 = Vst::kPrefetch, 2 = Vst::kOffline
// Any other value is rejected with RACK_VST3_ERROR_INVALID_PARAM rather than
// guessed at. The mode is fixed here because setupProcessing may only be
// called while the instance is inactive: an instance is born in the mode it
// will render in and is never switched.
//
// Returns 0 on success, negative error code on failure
// A second initialize of an instance leaves the hand-off part, the id map and the binding of
// performEdit forwarding as the first set them up (a plugin's own thread may be calling
// performEdit), and is refused with RACK_VST3_ERROR_GENERIC if the plugin now lists different
// parameter ids.
int rack_vst3_plugin_initialize(RackVST3Plugin* plugin, double sample_rate, uint32_t max_block_size,
                                int32_t process_mode,
                                const uint8_t* initial_state, size_t initial_state_size);

// Check if plugin is initialized
int rack_vst3_plugin_is_initialized(RackVST3Plugin* plugin);

// Reset plugin state
// Clears all internal buffers, delay lines, and state without changing parameters.
// Useful for clearing reverb tails, delay lines, etc. between songs or after preset changes.
//
// Returns:
//   0 (RACK_VST3_OK) on success
//   RACK_VST3_ERROR_NOT_INITIALIZED if plugin is not initialized
//   negative error code on failure
//
// Thread-safety: Should be called from a non-realtime thread.
int rack_vst3_plugin_reset(RackVST3Plugin* plugin);

// Get input channel count
// Returns number of input channels, or 0 if not initialized or query failed
// Thread-safety: Should be called after initialize()
int rack_vst3_plugin_get_input_channels(RackVST3Plugin* plugin);

// Get output channel count
// Returns number of output channels, or 0 if not initialized or query failed
// Thread-safety: Should be called after initialize()
int rack_vst3_plugin_get_output_channels(RackVST3Plugin* plugin);

// Get the plugin's own reported processing latency, in samples (the delay
// its own processing introduces between input and output -- e.g. lookahead
// limiters, linear-phase EQs, convolution). Returns 0 if not initialized,
// if the plugin has no processor interface, or if the plugin genuinely
// reports zero latency (the common case for most instruments/effects).
// Thread-safety: Should be called after initialize(), from the UI/control
// thread (mirrors the VST3 SDK's own "[UI-thread & Setup Done]" contract
// for IAudioProcessor::getLatencySamples()).
uint32_t rack_vst3_plugin_get_latency_samples(RackVST3Plugin* plugin);

// Bus facts. Once the plugin is initialized, the bus counts, the bus info and
// rack_vst3_plugin_emits_midi below answer from what initialize recorded and
// make no plugin call, so either half of a split instance may ask; before
// initialize they query the component live, which only the whole instance can
// do.

// Returns the number of audio output buses the plugin declares (>= 0), or a
// negative RACK_VST3_ERROR_* code on failure. This is the bus COUNT, distinct
// from rack_vst3_plugin_get_output_channels (which reports only bus 0's
// channel count).
int rack_vst3_plugin_get_output_bus_count(RackVST3Plugin* plugin);

// Returns the number of audio input buses the plugin declares (>= 0), or a
// negative RACK_VST3_ERROR_* code on failure.
int rack_vst3_plugin_get_input_bus_count(RackVST3Plugin* plugin);

// Fills `channels_out` with the channel count of output bus `bus_index`, and
// (if `name_out` is non-null) copies up to `name_out_size - 1` bytes of the
// bus's UTF-8 name into `name_out`, null-terminated. Returns RACK_VST3_OK on
// success, or a negative RACK_VST3_ERROR_* code (RACK_VST3_ERROR_INVALID_PARAM
// if bus_index is out of range).
int rack_vst3_plugin_get_output_bus_info(
    RackVST3Plugin* plugin,
    int32_t bus_index,
    uint32_t* channels_out,
    char* name_out,
    size_t name_out_size);

// Fills `channels_out` with the channel count of input bus `bus_index`, and
// (if `name_out` is non-null) copies up to `name_out_size - 1` bytes of the
// bus's UTF-8 name into `name_out`, null-terminated. Returns RACK_VST3_OK on
// success, or a negative RACK_VST3_ERROR_* code (RACK_VST3_ERROR_INVALID_PARAM
// if bus_index is out of range).
int rack_vst3_plugin_get_input_bus_info(
    RackVST3Plugin* plugin,
    int32_t bus_index,
    uint32_t* channels_out,
    char* name_out,
    size_t name_out_size);

// Process audio (planar format - one buffer per channel)
// Uses planar (non-interleaved) audio format matching VST3 internal format.
// This enables zero-copy processing in effect chains.
//
// inputs: array of input channel pointers (e.g., [left_ptr, right_ptr] for stereo)
// num_input_channels: number of input channels
// outputs: array of output channel pointers (e.g., [left_ptr, right_ptr] for stereo)
// num_output_channels: number of output channels
// frames: number of frames to process
//
// Channel Layout Examples:
//   Mono:   inputs = [mono_ptr], num_input_channels = 1
//   Stereo: inputs = [left_ptr, right_ptr], num_input_channels = 2
//   5.1:    inputs = [L, R, C, LFE, SL, SR], num_input_channels = 6
//
// Returns 0 on success, negative error code on failure
int rack_vst3_plugin_process(
    RackVST3Plugin* plugin,
    const float* const* inputs,
    uint32_t num_input_channels,
    float* const* outputs,
    uint32_t num_output_channels,
    uint32_t frames
);

// Describes one additional (non-main) output bus to capture in the same
// process() call as `rack_vst3_plugin_process_multi_bus`. `bus_index` must
// be >= 1 (bus 0 is the main bus, already covered by that function's own
// `outputs`/`num_output_channels` parameters). `channels` is a planar
// (one-pointer-per-channel) array like `outputs` above, with exactly
// `channel_count` entries; `channel_count` must exactly match the channel
// count `rack_vst3_plugin_get_output_bus_info` reports for `bus_index`.
typedef struct {
    int32_t bus_index;
    float* const* channels;
    uint32_t channel_count;
} RackVST3ExtraOutputBus;

// Describes one additional (non-main) input bus to feed in the same
// process() call as `rack_vst3_plugin_process_multi_bus`. `bus_index` must
// be >= 1 (bus 0 is the main bus, already covered by that function's own
// `inputs`/`num_input_channels` parameters). `channels` is a planar
// (one-pointer-per-channel) array, read-only from the host's perspective,
// with exactly `channel_count` entries; `channel_count` must exactly match
// the channel count `rack_vst3_plugin_get_input_bus_info` reports for
// `bus_index`.
typedef struct {
    int32_t bus_index;
    const float* const* channels;
    uint32_t channel_count;
} RackVST3ExtraInputBus;

// Forward declaration of the MIDI event struct (defined in full in the MIDI
// API section below). Declared here so rack_vst3_plugin_process_multi_bus can
// capture the plugin's own emitted MIDI output events into a caller buffer.
typedef struct RackVST3MidiEvent RackVST3MidiEvent;

// Process audio, capturing the main output bus (bus 0, same semantics as
// `rack_vst3_plugin_process`) plus zero or more additional output buses in
// the same underlying VST3 `process()` call.
//
// A VST3 plugin computes every *activated* output bus in a single
// `process()` call regardless of how many the host actually captures;
// `rack_vst3_plugin_initialize` now activates every bus the plugin
// declares. This function lets a caller additionally bind real buffers to
// buses beyond bus 0 (e.g. a drum plugin's per-instrument buses) instead of
// letting their audio fall into the internal silent dummy buffer that
// `rack_vst3_plugin_process` leaves them pointed at. Symmetrically,
// `extra_input_buses` lets a caller feed real buffers into input buses
// beyond bus 0 (e.g. an effect plugin's per-instrument input buses) in the
// same call, instead of leaving them unbound.
//
// inputs, num_input_channels, outputs, num_output_channels, frames: exactly
// as `rack_vst3_plugin_process` (bus 0 / main bus semantics, identical
// validation).
//
// extra_output_buses: array of `num_extra_output_buses` requests for
// additional output buses (bus index >= 1) to capture in this same call.
// Each entry's `bus_index` must be in range and its `channel_count` must
// exactly match that bus's declared channel count, or this call fails with
// RACK_VST3_ERROR_INVALID_PARAM (and no buffer pointers are rebound at
// all -- validation happens before any process_data mutation). Pass NULL /
// 0 to behave exactly like `rack_vst3_plugin_process`.
//
// extra_input_buses: array of `num_extra_input_buses` requests for
// additional input buses (bus index >= 1) to feed in this same call. Each
// entry's `bus_index` must be in range and its `channel_count` must exactly
// match that bus's declared channel count (see
// `rack_vst3_plugin_get_input_bus_info`), or this call fails with
// RACK_VST3_ERROR_INVALID_PARAM (and no buffer pointers are rebound at
// all -- validation happens before any process_data mutation, exactly as
// for `extra_output_buses`). Duplicate `bus_index` values across the array
// are also rejected. Pass NULL / 0 to feed no extra input buses.
//
// output_events_out: caller-owned buffer that receives the MIDI events the
// plugin itself emits during this process() call (e.g. from an arpeggiator or
// MIDI-FX plugin), decoded into `RackVST3MidiEvent`s. Pass NULL (together with
// output_events_capacity == 0) to skip output-MIDI capture entirely -- this is
// byte-for-byte identical to the audio-only behavior for callers that don't
// want emitted MIDI. Only event buses activated by
// rack_vst3_plugin_initialize (which now activates event output buses) can
// populate this.
//
// output_events_capacity: number of `RackVST3MidiEvent` slots in
// output_events_out. At most this many events are written; if the plugin
// emitted more, the buffer is truncated but *num_output_events_out still
// reports the true total.
//
// num_output_events_out: written with the true count of emitted MIDI events
// (which may exceed output_events_capacity, indicating truncation), or NULL to
// skip receiving the count. Written 0 when no capture is requested.
//
// Returns 0 on success, negative error code on failure.
//
// # Thread-safety
//
// Same as `rack_vst3_plugin_process`: real-time-safe (no allocation), must
// not be called concurrently on the same plugin from multiple threads.
int rack_vst3_plugin_process_multi_bus(
    RackVST3Plugin* plugin,
    const float* const* inputs,
    uint32_t num_input_channels,
    float* const* outputs,
    uint32_t num_output_channels,
    uint32_t frames,
    const RackVST3ExtraOutputBus* extra_output_buses,
    size_t num_extra_output_buses,
    const RackVST3ExtraInputBus* extra_input_buses,
    size_t num_extra_input_buses,
    RackVST3MidiEvent* output_events_out,
    size_t output_events_capacity,
    size_t* num_output_events_out
);

// Returns whether the plugin declares any event OUTPUT bus (i.e. whether it
// can emit its own MIDI, such as an arpeggiator or MIDI-FX plugin). Mirrors
// rack_vst3_plugin_get_output_bus_count's style, including answering from
// what initialize recorded once initialized. Returns false if `plugin` or its
// component is NULL, or if it declares no event output bus.
bool rack_vst3_plugin_emits_midi(RackVST3Plugin* plugin);

// Get parameter count
// Thread-safety: Read-only after initialization. Safe to call from any thread.
int rack_vst3_plugin_parameter_count(RackVST3Plugin* plugin);

// Get parameter value (normalized 0.0 to 1.0)
// Returns 0 on success, negative error code on failure
// Thread-safety: Can be called from any thread, but the same plugin instance
// must not be accessed concurrently.
int rack_vst3_plugin_get_parameter(RackVST3Plugin* plugin, uint32_t index, float* value);

// Set parameter value (normalized 0.0 to 1.0). ALSO calls
// IEditController::setParamNormalized synchronously, on whatever thread
// calls this function, so the controller (and therefore any GUI) reflects
// the new value immediately -- a plugin's parameter-changed handler can do
// arbitrary non-realtime work in response (allocation, UI updates), so this
// function is NOT real-time-safe and must not be called from an audio
// thread. Use rack_vst3_plugin_queue_parameter_change instead for automation
// applied from the audio thread; this function remains for genuinely
// non-realtime callers (e.g. loading a preset, or a user turning a knob on
// the main thread) that also need the controller/GUI kept in sync.
//
// In addition to the controller call above, this also queues the value into
// the same per-block automation queue rack_vst3_plugin_queue_parameter_change
// uses, so the plugin's audio processor receives the change on its next
// rack_vst3_plugin_process[_multi_bus] call either way.
// Returns 0 on success, negative error code on failure.
// Thread-safety: Can be called from any thread, but the same plugin instance
// must not be accessed concurrently. NOT real-time-safe (see above).
// Note: Calling during audio processing may cause clicks/pops.
int rack_vst3_plugin_set_parameter(RackVST3Plugin* plugin, uint32_t index, float value);
int rack_vst3_plugin_set_parameter_by_id(RackVST3Plugin* plugin, uint32_t param_id, float value);

// The controller half's parameter write: clamps to [0.0, 1.0] and calls
// IEditController::setParamNormalized, and nothing else. Unlike
// rack_vst3_plugin_set_parameter it does not queue the value for the
// processor, so it may run while the processor half processes on another
// thread; the processor learns the value through
// rack_vst3_plugin_queue_parameter_change on its own thread.
// Returns 0 on success, RACK_VST3_ERROR_INVALID_PARAM for an out-of-range
// index or a plugin without a controller.
int rack_vst3_plugin_controller_set_parameter(RackVST3Plugin* plugin, uint32_t index, float value);

// Queue a normalized parameter value change ([0.0, 1.0], clamped) to be
// delivered to the plugin's audio processor on the *next*
// rack_vst3_plugin_process / rack_vst3_plugin_process_multi_bus call, via
// VST3's IParameterChanges automation mechanism -- the same delivery path
// real VST3 hosts use for per-block parameter automation.
//
// Unlike rack_vst3_plugin_set_parameter, this does NOT call
// IEditController::setParamNormalized -- it never touches the controller, so
// it is real-time-safe and may be called from the audio thread immediately
// before rack_vst3_plugin_process[_multi_bus]. Because it skips the
// controller call, the plugin's UI/controller-side parameter cache (and
// therefore any GUI) will NOT reflect the change; use
// rack_vst3_plugin_set_parameter from a non-realtime thread instead when
// that matters (e.g. loading a preset).
//
// index: parameter index (see rack_vst3_plugin_parameter_info), not a raw
// VST3 param ID.
//
// The queued point is delivered at sample offset 0 of the next process call.
// The queue is cleared after every process call (see
// rack_vst3_plugin_process), so nothing queued here is ever left stale for a
// later, unrelated process call.
//
// Returns 0 on success, negative error code (e.g. RACK_VST3_ERROR_INVALID_PARAM
// for an out-of-range index) on failure.
// Thread-safety: real-time-safe -- rack_vst3_plugin_initialize pre-creates
// one ParameterValueQueue per known parameter (via ParameterChanges::
// setMaxParameters) before returning, so every call this function makes into
// input_param_changes takes its allocation-free reuse branch; no allocation
// occurs, full stop, once initialize() has returned. Must not be called
// concurrently with rack_vst3_plugin_process[_multi_bus] or other plugin
// operations on the same plugin.
int rack_vst3_plugin_queue_parameter_change(RackVST3Plugin* plugin, uint32_t index, float value);

uint32_t rack_vst3_plugin_get_midi_pc_param_id(RackVST3Plugin* plugin, int channel);

// Take the restart flags the plugin has passed to
// IComponentHandler::restartComponent since the last take (the VST3
// RestartFlags of ivsteditcontroller.h, ORed together), clearing them. 0 when
// none were raised. Recording is one atomic per instance, so the plugin may
// raise them from any thread; rack does nothing else with them.
// Thread-safety: any thread; a host takes them on its controller thread.
uint32_t rack_vst3_plugin_take_restart_flags(RackVST3Plugin* plugin);

// What rack_vst3_plugin_take_value_changes reports, ORed together.
#define RACK_VST3_VALUES_REPORTED  1u  // the processor reported values; the controller was told them
#define RACK_VST3_VALUES_EDITED    2u  // the plugin passed performEdit (its GUI or an internal edit)
#define RACK_VST3_VALUES_REQUESTED 4u  // the plugin asked, by restartComponent, for a re-read of values

// Whether rack_vst3_plugin_take_value_changes would report anything now, answered from atomics
// alone: the plugin edited a value, asked for its values to be read again, or its processor
// reported one. A report that take would discard (a read-only parameter is never recorded) is
// not counted separately, so a true answer may take to nothing. Calls no plugin code and takes no
// lock, so a host may ask every tick, even for a plugin whose controller must not be called while
// it processes, and call take only when it is true.
// Thread-safety: any thread.
bool rack_vst3_plugin_value_changes_pending(RackVST3Plugin* plugin);

// The write generation protocol (see `Handoff` in vst3_instance.cpp for the argument). A host that
// writes a parameter while the instance is split does three things, in this order, for a parameter
// it will also tell the audio thread of through its own slot: it asks for a generation with
// rack_vst3_plugin_begin_host_write (any controller-thread call, no plugin code), hands the value
// and that generation to the audio thread, which delivers them with
// rack_vst3_plugin_queue_parameter_change_stamped, and writes the controller with
// rack_vst3_plugin_controller_set_parameter. A report the plugin makes before it was delivered the
// newest generation is then known to be older than the host's write and is dropped by the take.
// begin_host_write returns 0 for an index out of range.
// Thread-safety: the controller thread.
uint32_t rack_vst3_plugin_begin_host_write(RackVST3Plugin* plugin, uint32_t index);

// rack_vst3_plugin_queue_parameter_change that also records `generation` as the one the plugin was
// last given for the parameter, so the reports it makes after are stamped with it.
// Thread-safety and real-time safety: as rack_vst3_plugin_queue_parameter_change.
int rack_vst3_plugin_queue_parameter_change_stamped(RackVST3Plugin* plugin, uint32_t index,
                                                    float value, uint32_t generation);

// The values a plugin with a separate controller passed to performEdit since the last take, as
// (index, value) pairs written to the two arrays, at most `capacity` of them; returns how many.
// An edit is dropped when the host has written the same parameter since the plugin made it
// (begin_host_write was called for that parameter after the edit): the host's value is the newer
// and the controller holds it. An edit made in the instant between begin_host_write and the host's
// own controller write survives that write, a window of one controller call. A state write, a
// preset load and a reset discard edits nobody took, as they discard reports.
// The VST3 standard asks the host to hand these to the processor, which the controller alone does
// not do: the caller delivers each as it would a host write (begin_host_write, then the stamped
// queue; the controller already holds the value). 0 for a component that is its own controller.
// Thread-safety: the controller thread.
size_t rack_vst3_plugin_take_edits(RackVST3Plugin* plugin, uint32_t* indices, float* values, size_t capacity);

// Take what the plugin did to its own parameter values since the last take, ORed from the
// RACK_VST3_VALUES_* bits; 0 when it did nothing. A value the processor reported through its
// output parameter changes during process() is handed to the controller here, unless it is older
// than the host's newest write of that parameter (above), and the values of read-only parameters
// are forwarded without being counted. The indices of the parameters whose reported value was
// applied are written to `reported_indices` (at most `capacity`) and counted in `reported_count`,
// both of which may be NULL, so a host can read just those entries again
// (IEditController::setParamNormalized, as the VST3 standard asks of a host), so a read of the
// controller afterwards gives the value the plugin is using. A host that has not written the same
// parameter since is told the reported value; a host write (noted by rack_vst3_plugin_begin_host_write)
// discards a report made before it. The audio thread records with atomics alone.
// Thread-safety: the controller thread only; it calls the controller.
uint32_t rack_vst3_plugin_take_value_changes(RackVST3Plugin* plugin, uint32_t* reported_indices,
                                             size_t capacity, size_t* reported_count);

// How many messages between the component and a separate controller were
// discarded because they were sent from a thread other than the one that
// constructed the instance (the audio thread, or a plugin's own background
// thread): the standard keeps these messages on the UI thread, and delivering
// one elsewhere would run controller code beside the host's own controller
// calls. Written as 0 for a plugin whose component is its own controller.
// Either out-pointer may be NULL.
// Thread-safety: any thread; the counts are atomics.
void rack_vst3_plugin_discarded_messages(RackVST3Plugin* plugin, uint64_t* component_to_controller,
                                         uint64_t* controller_to_component);

// Re-read every parameter's description (title, units, default, flags, step
// count) from the controller, after the plugin reported
// kParamTitlesChanged. Parameter ids are never rewritten, because the
// processor half reads them on the audio thread: if the count or any id
// differs from what initialize recorded, this returns
// RACK_VST3_PARAMETER_IDS_CHANGED and changes nothing (the plugin needs a new
// instance). Returns RACK_VST3_OK once the descriptions are replaced,
// RACK_VST3_ERROR_NOT_INITIALIZED before initialize.
// Thread-safety: the controller half's.
int rack_vst3_plugin_refresh_parameter_titles(RackVST3Plugin* plugin);

// What the host tells a plugin about the transport for the next block.
// tempo is in BPM; playing is nonzero while the transport runs;
// project_time_samples is the host's position in samples and
// project_time_music the same position in quarter notes (1.0 == one quarter
// note). bar_known says whether the host has a bar to report: when nonzero,
// bar_position_music (the start of the bar the position falls in, in quarter
// notes) and time_sig_numerator / time_sig_denominator (the bar's time
// signature, for example 7 and 8) are valid; when zero those three fields are
// ignored.
typedef struct {
    double tempo;
    int32_t playing;
    int64_t project_time_samples;
    double project_time_music;
    int32_t bar_known;
    double bar_position_music;
    int32_t time_sig_numerator;
    int32_t time_sig_denominator;
} RackVST3Transport;

// Update the plugin's live process context from the host's transport.
// Writes directly into the plugin's persistent ProcessContext (built once
// during initialize and never rebuilt), which the plugin reads on every
// subsequent process() call.
//
// tempo, playing, project_time_samples and project_time_music are written
// every call, and this call is the ONLY thing that ever writes the position
// fields:
//   project_time_samples -> projectTimeSamples, the host's position in
//     samples. This library never advances it itself, so a plugin loaded
//     partway through a session, or one re-initialized mid-session, is told
//     where the host really is rather than restarting from sample zero.
//   project_time_music   -> projectTimeMusic, the same position in quarter
//     notes; kProjectTimeMusicValid is advertised.
//
// The bar is advertised only when the host has one. With bar_known nonzero,
// barPositionMusic, timeSigNumerator and timeSigDenominator are written from
// the struct and kBarPositionValid and kTimeSigValid are both set. With
// bar_known zero both flags are cleared and the three fields are reset to a
// bar starting at 0.0 in 4/4, so a plugin that reads them without checking
// the flag finds a sane time signature rather than 0/0 or an earlier call's
// bar. Initialize advertises neither flag: until a call carries a bar, a
// plugin is told nothing about one. A struct rather than more positional
// arguments, so a swapped numerator and denominator cannot compile silently.
// A null transport, or a bar whose time_sig_numerator or time_sig_denominator
// is not positive, returns RACK_VST3_ERROR_INVALID_PARAM and changes nothing.
//
// Thread-safety: unlike rack_vst3_plugin_queue_parameter_change (queued for
// the audio thread to apply on its own next process() call), this writes
// the struct fields immediately with no queuing or locking -- the caller
// MUST call this only from the same thread that calls
// rack_vst3_plugin_process, immediately before it, never concurrently with
// a process() call in flight.
// Returns 0 on success, negative error code on failure.
int rack_vst3_plugin_set_transport(
    RackVST3Plugin* plugin,
    const RackVST3Transport* transport);

// Get parameter info
// name: output buffer for parameter name (allocated by caller)
// name_size: size of name buffer
// unit: output buffer for parameter unit string (allocated by caller, can be NULL)
// unit_size: size of unit buffer (ignored if unit is NULL)
// step_count: number of discrete steps (0 = continuous), or NULL to skip
// flags: raw VST3 ParameterInfo::ParameterFlags bitmask, or NULL to skip
// Returns 0 on success, negative error code on failure
int rack_vst3_plugin_parameter_info(
    RackVST3Plugin* plugin,
    uint32_t index,
    char* name,
    size_t name_size,
    float* min,
    float* max,
    float* default_value,
    char* unit,
    size_t unit_size,
    int32_t* step_count,
    int32_t* flags
);

// Get the display string for a normalized parameter value, as the plugin
// itself would render it (e.g. an amp-type step's model name). This is the
// VST3 IEditController::getParamStringByValue call.
//
// out_size: size of out buffer; out will be null-terminated
// Returns 0 on success, negative error code on failure
int rack_vst3_plugin_parameter_string_by_value(
    RackVST3Plugin* plugin,
    uint32_t index,
    float normalized_value,
    char* out,
    size_t out_size
);

// Convert a normalized parameter value (0.0-1.0) to the plugin's "plain"
// (native/real-world unit) value, e.g. actual milliseconds or Hz. This is
// the VST3 IEditController::normalizedParamToPlain call. Combine with
// ParameterInfo::unit for the unit label. Some plugins return the
// normalized value unchanged when no real plain-value mapping exists.
//
// Returns 0 on success, negative error code on failure
int rack_vst3_plugin_parameter_plain_value(
    RackVST3Plugin* plugin,
    uint32_t index,
    float normalized_value,
    double* out_plain
);

// Parse a display-style string (as a user might type it, or as
// rack_vst3_plugin_parameter_string_by_value would render it) into a
// normalized parameter value. This is the VST3
// IEditController::getParamValueByString call -- the inverse of
// rack_vst3_plugin_parameter_string_by_value. Whether the plugin accepts a
// bare number, a number with a unit suffix, or only its own exact display
// format is plugin-defined; not every plugin implements this meaningfully.
//
// Returns 0 on success, negative error code on failure (including when the
// plugin cannot parse the given string).
int rack_vst3_plugin_parameter_value_by_string(
    RackVST3Plugin* plugin,
    uint32_t index,
    const char* string,
    float* out_normalized
);

// Convert a plain (native/real-world unit) parameter value, e.g. actual
// milliseconds or Hz, to its normalized (0.0-1.0) form. This is the VST3
// IEditController::plainParamToNormalized call -- the inverse of
// rack_vst3_plugin_parameter_plain_value.
//
// Returns 0 on success, negative error code on failure
int rack_vst3_plugin_parameter_normalized_from_plain(
    RackVST3Plugin* plugin,
    uint32_t index,
    double plain_value,
    float* out_normalized
);

// ============================================================================
// Preset Management API
// ============================================================================

// Preset info struct
typedef struct {
    char name[256];
    int32_t preset_number;
} RackVST3PresetInfo;

// Get factory preset count
// Returns number of factory presets, or 0 if plugin has no presets
// Thread-safety: Read-only after initialization. Safe to call from any thread.
int rack_vst3_plugin_get_preset_count(RackVST3Plugin* plugin);

// Get preset info by index
// index: preset index (0 to preset_count - 1)
// name: output buffer for preset name (allocated by caller)
// name_size: size of name buffer
// category: output buffer for the preset's program-list name (allocated by
//           caller). Written as an empty string if the plugin's programs
//           aren't organized into named lists, or the list has no name.
// category_size: size of category buffer
// preset_number: output parameter for preset number (used with load_preset)
// Returns 0 on success, negative error code on failure
int rack_vst3_plugin_get_preset_info(
    RackVST3Plugin* plugin,
    uint32_t index,
    char* name,
    size_t name_size,
    char* category,
    size_t category_size,
    int32_t* preset_number
);

// Load a factory preset by preset number
// preset_number: the preset number from get_preset_info()
// Returns 0 on success, negative error code on failure
// Thread-safety: Should be called from the same thread that owns the plugin instance.
int rack_vst3_plugin_load_preset(RackVST3Plugin* plugin, int32_t preset_number);

// Set plugin state (restore full state including parameters, preset, etc.)
// data: state data (from a previous state read)
// size: size of state data in bytes
// Returns 0 on success, negative error code on failure
// Thread-safety: Should be called from the same thread that owns the plugin instance.
int rack_vst3_plugin_set_state(RackVST3Plugin* plugin, const uint8_t* data, size_t size);

// Same as rack_vst3_plugin_set_state, but the wait for async completion
// (e.g. sample loading) after setState is `pump_seconds` instead of a fixed
// 5.0 -- for a caller that will poll for real readiness itself afterward
// (e.g. by delivering a real note/signal and checking for real output)
// rather than trusting a fixed wait.
// Returns 0 on success, negative error code on failure
// Thread-safety: Should be called from the same thread that owns the plugin instance.
int rack_vst3_plugin_set_state_pumped(RackVST3Plugin* plugin, const uint8_t* data, size_t size, double pump_seconds);

// The bytes of one state read, owned by rack until rack_vst3_state_blob_free.
typedef struct RackVST3StateBlob RackVST3StateBlob;

// Read the plugin's full state, leaving the Processing state around the read
// (setProcessing(false), setActive(false), getState, then back). The
// conservative read for a plugin not known to keep its state consistent
// against process(); never call it on a split instance.
//
// Format: [uint32_t component_size | component bytes | controller bytes],
// the controller's part present only for a separate controller object.
// One getState call per object into a stream sized by what the plugin
// writes, so there is no size guess and no retry.
//
// Returns the blob, or NULL with *error (when error is non-NULL) set to
// RACK_VST3_ERROR_INVALID_PARAM, RACK_VST3_ERROR_NOT_INITIALIZED or
// RACK_VST3_ERROR_GENERIC (the component's getState failed).
// Thread-safety: the whole instance's, from the thread that owns it.
RackVST3StateBlob* rack_vst3_plugin_read_state(RackVST3Plugin* plugin, int* error);

// Read the plugin's state without leaving the Processing state: no
// setProcessing(false), no setActive(false), so the processor half may go on
// processing on the audio thread meanwhile. One getState call per object
// into a stream sized by what the plugin writes: no size guess, no retry.
// Same format as rack_vst3_plugin_read_state (the two share one writer).
//
// The VST3 standard allows IComponent::getState while processing; whether a
// given plugin synchronises its own state against process() is the plugin's
// and is not checked here.
//
// Returns the blob, or NULL with *error (when error is non-NULL) set to
// RACK_VST3_ERROR_INVALID_PARAM, RACK_VST3_ERROR_NOT_INITIALIZED or
// RACK_VST3_ERROR_GENERIC (the component's getState failed).
// Thread-safety: the controller half's; a controller-group function (see
// "The two halves of an instance" above).
RackVST3StateBlob* rack_vst3_plugin_read_state_while_processing(RackVST3Plugin* plugin, int* error);

// The blob's bytes and their count. NULL / 0 for a NULL blob.
const uint8_t* rack_vst3_state_blob_data(const RackVST3StateBlob* blob);
size_t rack_vst3_state_blob_size(const RackVST3StateBlob* blob);

// Free a blob. NULL is a no-op.
void rack_vst3_state_blob_free(RackVST3StateBlob* blob);

// ============================================================================
// MIDI API
// ============================================================================

// MIDI event types (matches VST3 event types)
typedef enum {
    RACK_VST3_MIDI_NOTE_ON = 0x90,
    RACK_VST3_MIDI_NOTE_OFF = 0x80,
    RACK_VST3_MIDI_POLYPHONIC_AFTERTOUCH = 0xA0,
    RACK_VST3_MIDI_CONTROL_CHANGE = 0xB0,
    RACK_VST3_MIDI_PROGRAM_CHANGE = 0xC0,
    RACK_VST3_MIDI_CHANNEL_AFTERTOUCH = 0xD0,
    RACK_VST3_MIDI_PITCH_BEND = 0xE0,
} RackVST3MidiEventType;

// MIDI event struct (forward-declared above for
// rack_vst3_plugin_process_multi_bus's output-capture parameters).
typedef struct RackVST3MidiEvent {
    uint32_t sample_offset;  // Sample offset within buffer
    uint8_t status;          // MIDI status byte
    uint8_t data1;           // First data byte (note/CC number)
    uint8_t data2;           // Second data byte (velocity/value)
    uint8_t channel;         // MIDI channel (0-15)
} RackVST3MidiEvent;

// Send MIDI events to plugin
// events: array of MIDI events
// event_count: number of events in array
//
// NOTE: VST3 has native events for Note On/Off and Polyphonic Aftertouch. Control Change,
//       Program Change, Channel Aftertouch and Pitch Bend are delivered as a
//       LegacyMIDICCOutEvent whose controlNumber is the VST3 SDK's own ControllerNumbers
//       entry (ivstmidicontrollers.h): the controller number for a Control Change,
//       kCtrlProgramChange (130) for Program Change (value = program), kAfterTouch (128) for
//       Channel Aftertouch (value = pressure) and kPitchBend (129) for Pitch Bend (value = LSB,
//       value2 = MSB). A plugin that does not read this event type ignores these messages.
//
// Returns 0 on success, negative error code on failure
// Thread-safety: Should be called from the same thread that owns the plugin instance.
// Not safe to call concurrently with process() or other plugin operations.
int rack_vst3_plugin_send_midi(
    RackVST3Plugin* plugin,
    const RackVST3MidiEvent* events,
    uint32_t event_count
);

#ifdef __cplusplus
}
#endif

#endif // RACK_VST3_H
