use dinero_orchard as suite;

const MAGIC: [u8; 8] = *b"DNORCH02";
const WIRE_VERSION: u8 = 2;
pub(crate) const BUNDLE_VERSION: suite::bundle::BundleVersion =
    suite::bundle::BundleVersion::orchard_v2();
#[path = "../../orchard_backend/src/bundle_codec.rs"]
pub(crate) mod codec;
const LEG_TAG: &[u8; 8] = b"DNMCRED1";
const FLAGS: suite::bundle::Flags = suite::bundle::Flags::SPENDS_DISABLED;
#[path = "leg.rs"]
pub(crate) mod leg;

#[path = "../../orchard_backend/src/action_wire.rs"]
mod action_wire;
