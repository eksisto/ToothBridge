// Wire format of the `input-event` payload emitted by the global grab.
//
// The frontend hand-writes the matching `InputEventPayload` interface in
// web/src/services/inputHandlers/globalCapture.ts, so a field rename on either
// side is invisible to both compilers. The struct lives outside the
// `global-input` feature gate so the contract test runs in the default build;
// shared/input_event_contract.json is the single fixture both tests compare.

use serde::Serialize;

#[allow(dead_code)] // only constructed by grab_impl or the tests
#[derive(Serialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct InputFrame {
    pub x: i32,
    pub y: i32,
}

#[allow(dead_code)] // only constructed by grab_impl or the tests
#[derive(Serialize, Clone, Debug, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct InputEvent {
    // "key_down" | "mouse_frames" | "mouse_down" | "mouse_up" | "wheel"
    pub kind: String,
    // rdev key translated to the JS `e.key`-style names the HIDMap expects
    pub key: Option<String>,
    // active modifiers at event time ("Control" / "Shift" / "Alt" / "Meta")
    pub modifiers: Vec<String>,
    // 1 = left, 2 = right, 3 = middle
    pub button: Option<u8>,
    pub frames: Option<Vec<InputFrame>>,
    // wheel steps, negative = down/left
    pub delta_y: Option<i64>,
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> InputEvent {
        InputEvent {
            kind: "wheel".into(),
            key: None,
            modifiers: vec!["Shift".into()],
            button: None,
            frames: Some(vec![InputFrame { x: 1, y: -2 }]),
            delta_y: Some(-1),
        }
    }

    #[test]
    fn payload_matches_the_shared_contract_fixture() {
        let fixture: serde_json::Value =
            serde_json::from_str(include_str!("../../shared/input_event_contract.json"))
                .expect("shared/input_event_contract.json must be valid JSON");
        assert_eq!(serde_json::to_value(sample()).unwrap(), fixture);
    }

    #[test]
    fn delta_y_is_camel_case_on_the_wire() {
        let value = serde_json::to_value(sample()).unwrap();
        assert!(value.get("deltaY").is_some());
        assert!(value.get("delta_y").is_none());
    }
}
