use orchard as suite;

const MAGIC: [u8; 8] = *b"DNORCH01";
const WIRE_VERSION: u8 = 1;
pub(crate) const BUNDLE_VERSION: suite::bundle::BundleVersion =
    suite::bundle::BundleVersion::orchard_v2();
#[allow(
    dead_code,
    reason = "wallet construction reads historical funding; the fixture tests exercise the full historical codec"
)]
#[path = "../../orchard_backend/src/bundle_codec.rs"]
pub(crate) mod codec;

#[allow(
    dead_code,
    reason = "the shared historical action serializer is also used by the fixture tests"
)]
#[path = "../../orchard_backend/src/action_wire.rs"]
mod action_wire;
