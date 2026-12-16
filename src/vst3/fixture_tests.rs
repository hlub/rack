//! Tests against the fixture plugin (`rack-sys/test/fixture_plugin`), which
//! records what the host did to it in its own state, so these tests can
//! assert on what reached the plugin rather than only on what rack returned.

use crate::{MidiEvent, MidiEventKind, PluginInstance, PluginScanner, ProcessMode};

use super::test_support::{
    control_number, fixture_info, load_fixture, parse_fixture_state, serial_plugin_test, Buffers,
    ReceivedContext, ReceivedEvent, FIXTURE_BLOCK,
};
use super::{BarPosition, Transport};

/// Every bus fact the controller half answers without a plugin call.
fn bus_facts(plugin: &super::Vst3Plugin) -> (Vec<(usize, String)>, Vec<(usize, String)>, bool) {
    let outputs = (0..2).map(|bus| plugin.output_bus_info(bus).expect("output bus info")).collect();
    let inputs = (0..1).map(|bus| plugin.input_bus_info(bus).expect("input bus info")).collect();
    (outputs, inputs, plugin.emits_midi())
}

#[test]
fn bus_facts_recorded_at_initialize_match_the_live_answers() {
    let _serial = serial_plugin_test();
    let Some((scanner, info)) = fixture_info() else { return };
    let mut plugin = scanner.load(&info).expect("the fixture should load");

    let live = bus_facts(&plugin);
    plugin.initialize(48000.0, FIXTURE_BLOCK, ProcessMode::Realtime).expect("initialize");
    let recorded = bus_facts(&plugin);

    assert_eq!(recorded, live, "what initialize recorded must equal the live answers");
    assert_eq!(
        recorded,
        (
            vec![(2, "Main Out".to_string()), (1, "Aux Out".to_string())],
            vec![(2, "Main In".to_string())],
            true,
        ),
        "the fixture declares a stereo main output, a mono aux, a stereo input and MIDI out"
    );
    assert!(plugin.output_bus_info(2).is_err(), "a bus past the last is refused");
}

#[test]
fn fixture_loads_processes_and_reports_its_counters() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };

    let mut buffers = Buffers::new(plugin.input_channels(), plugin.output_channels());
    for _ in 0..3 {
        buffers
            .with(|inputs, outputs| plugin.process(inputs, outputs, FIXTURE_BLOCK))
            .expect("the fixture should process");
    }

    let counters = parse_fixture_state(&plugin.get_state().expect("the fixture's state should read"));
    assert_eq!(counters.process_calls, 3, "every process call should reach the fixture");
    assert_eq!(counters.points, [0; super::test_support::param::COUNT]);
}

/// Process `blocks` blocks through a fixture initialized in `mode` and say how many of
/// its process calls were told the pass was offline, next to how many there were.
fn process_calls_told_offline(mode: ProcessMode, blocks: usize) -> (u64, u64) {
    let Some((scanner, info)) = fixture_info() else { return (0, 0) };
    let mut plugin = scanner.load(&info).expect("the fixture should load");
    plugin.initialize(48000.0, FIXTURE_BLOCK, mode).expect("initialize");
    let mut buffers = Buffers::new(plugin.input_channels(), plugin.output_channels());
    for _ in 0..blocks {
        buffers
            .with(|inputs, outputs| plugin.process(inputs, outputs, FIXTURE_BLOCK))
            .expect("the fixture should process");
    }
    let counters = parse_fixture_state(&plugin.get_state().expect("the fixture's state should read"));
    (counters.offline_process_calls, counters.process_calls)
}

#[test]
fn every_block_of_an_offline_instance_tells_the_plugin_the_pass_is_offline() {
    let _serial = serial_plugin_test();
    if fixture_info().is_none() {
        return;
    }
    assert_eq!(
        process_calls_told_offline(ProcessMode::Offline, 3),
        (3, 3),
        "the per-call process mode, which a plugin is told to read, must say offline on every block"
    );
}

#[test]
fn no_block_of_a_realtime_instance_is_told_the_pass_is_offline() {
    let _serial = serial_plugin_test();
    if fixture_info().is_none() {
        return;
    }
    assert_eq!(process_calls_told_offline(ProcessMode::Realtime, 3), (0, 3));
}

/// One message of each kind that has no VST3 event of its own, on distinct
/// channels, with a pitch bend whose LSB (0x34) and MSB (0x24) differ.
fn controller_messages() -> [MidiEventKind; 4] {
    [
        MidiEventKind::ControlChange { controller: 7, value: 99, channel: 2 },
        MidiEventKind::ProgramChange { program: 42, channel: 3 },
        MidiEventKind::ChannelAftertouch { pressure: 77, channel: 4 },
        MidiEventKind::PitchBend { value: 0x1234, channel: 5 },
    ]
}

fn at_block_start(kind: MidiEventKind) -> MidiEvent {
    MidiEvent { sample_offset: 0, kind }
}

#[test]
fn control_change_program_change_channel_pressure_and_pitch_bend_reach_the_plugin_under_the_sdks_numbers() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };

    let events: Vec<MidiEvent> = controller_messages().into_iter().map(at_block_start).collect();
    plugin.processor_mut().send_midi(&events).expect("the fixture should accept the events");
    let mut buffers = Buffers::new(plugin.input_channels(), plugin.output_channels());
    buffers
        .with(|inputs, outputs| plugin.process(inputs, outputs, FIXTURE_BLOCK))
        .expect("the fixture should process");

    let counters = parse_fixture_state(&plugin.get_state().expect("the fixture's state should read"));
    assert_eq!(
        counters.events,
        vec![
            ReceivedEvent::legacy(7, 2, 99, 0),
            ReceivedEvent::legacy(control_number::PROGRAM_CHANGE, 3, 42, 0),
            ReceivedEvent::legacy(control_number::AFTER_TOUCH, 4, 77, 0),
            ReceivedEvent::legacy(control_number::PITCH_BEND, 5, 0x34, 0x24),
        ],
        "a control change keeps its controller number, and the other three use the SDK's \
         kCtrlProgramChange, kAfterTouch and kPitchBend with the value (and for a pitch bend \
         the LSB then the MSB) in the event's value fields"
    );
}

#[test]
fn a_controller_event_the_plugin_emits_decodes_to_the_message_that_was_sent() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };

    let sent: Vec<MidiEvent> = controller_messages().into_iter().map(at_block_start).collect();
    plugin.processor_mut().send_midi(&sent).expect("the fixture should accept the events");
    let mut buffers = Buffers::new(plugin.input_channels(), plugin.output_channels());
    let mut emitted = Vec::new();
    buffers
        .with(|inputs, outputs| {
            plugin.process_multi_bus(inputs, &[], outputs, &mut [], FIXTURE_BLOCK, Some(&mut emitted))
        })
        .expect("the fixture should process");

    assert_eq!(emitted, sent, "the fixture hands each controller event back, and rack decodes it");
}

/// Process one block through the fixture after telling it `transport`, and return the
/// process context that block was given, or `None` when the fixture is not built.
fn context_told(plugin: &mut super::Vst3Plugin, transport: Option<&Transport>) -> ReceivedContext {
    if let Some(transport) = transport {
        plugin.set_transport(transport).expect("the transport should be accepted");
    }
    let mut buffers = Buffers::new(plugin.input_channels(), plugin.output_channels());
    buffers
        .with(|inputs, outputs| plugin.process(inputs, outputs, FIXTURE_BLOCK))
        .expect("the fixture should process");
    parse_fixture_state(&plugin.get_state().expect("the fixture's state should read")).context
}

fn transport_with(bar: Option<BarPosition>) -> Transport {
    Transport { tempo: 90.0, playing: true, project_time_samples: 48000, project_time_music: 3.0, bar }
}

#[test]
fn a_bar_given_reaches_the_plugin_with_both_flags_and_its_exact_values() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };
    let bar = BarPosition { position_music: 1.5, numerator: 7, denominator: 8 };
    let context = context_told(&mut plugin, Some(&transport_with(Some(bar))));
    assert_ne!(context.state & ReceivedContext::BAR_POSITION_VALID, 0, "the bar position is valid");
    assert_ne!(context.state & ReceivedContext::TIME_SIG_VALID, 0, "the time signature is valid");
    assert_ne!(context.state & ReceivedContext::PLAYING, 0);
    assert_ne!(context.state & ReceivedContext::PROJECT_TIME_MUSIC_VALID, 0);
    assert_eq!((context.time_sig_numerator, context.time_sig_denominator), (7, 8));
    assert_eq!(context.bar_position_music, 1.5);
    assert_eq!(context.project_time_music, 3.0);
}

#[test]
fn no_bar_given_clears_both_flags_and_leaves_a_four_four_placeholder() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };
    let context = context_told(&mut plugin, Some(&transport_with(None)));
    assert_eq!(context.state & ReceivedContext::BAR_POSITION_VALID, 0, "no bar position claimed");
    assert_eq!(context.state & ReceivedContext::TIME_SIG_VALID, 0, "no time signature claimed");
    assert_ne!(context.state & ReceivedContext::PLAYING, 0, "the rest of the transport still arrives");
    assert_ne!(context.state & ReceivedContext::PROJECT_TIME_MUSIC_VALID, 0);
    assert_eq!((context.time_sig_numerator, context.time_sig_denominator), (4, 4));
    assert_eq!(context.bar_position_music, 0.0);
    assert_eq!(context.project_time_music, 3.0);
}

#[test]
fn a_second_transport_overwrites_the_first_including_taking_the_bar_back() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };
    let three_four = BarPosition { position_music: 3.0, numerator: 3, denominator: 4 };
    let with_bar = context_told(&mut plugin, Some(&transport_with(Some(three_four))));
    assert_eq!((with_bar.time_sig_numerator, with_bar.time_sig_denominator), (3, 4));

    let six_eight = BarPosition { position_music: 4.5, numerator: 6, denominator: 8 };
    let replaced = context_told(&mut plugin, Some(&transport_with(Some(six_eight))));
    assert_eq!((replaced.time_sig_numerator, replaced.time_sig_denominator), (6, 8));
    assert_eq!(replaced.bar_position_music, 4.5);

    let without = context_told(&mut plugin, Some(&transport_with(None)));
    assert_eq!(without.state & (ReceivedContext::BAR_POSITION_VALID | ReceivedContext::TIME_SIG_VALID), 0);
    assert_eq!((without.time_sig_numerator, without.time_sig_denominator), (4, 4));
    assert_eq!(without.bar_position_music, 0.0, "an earlier bar is not left behind");
}

#[test]
fn a_fresh_instance_advertises_neither_a_bar_position_nor_a_time_signature() {
    let _serial = serial_plugin_test();
    let Some(mut plugin) = load_fixture() else { return };
    let context = context_told(&mut plugin, None);
    assert_eq!(context.state & (ReceivedContext::BAR_POSITION_VALID | ReceivedContext::TIME_SIG_VALID), 0);
    assert_ne!(context.state & ReceivedContext::PLAYING, 0, "the initial playing state is unchanged");
    assert_ne!(context.state & ReceivedContext::PROJECT_TIME_MUSIC_VALID, 0);
    assert_eq!((context.time_sig_numerator, context.time_sig_denominator), (4, 4));
}
