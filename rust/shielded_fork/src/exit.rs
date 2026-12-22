use exit_orchard as suite;

// The exit circuit alone accepts witnesses from the historical note tree.
pub(crate) const BUNDLE_VERSION: suite::bundle::BundleVersion =
    suite::bundle::BundleVersion::orchard_v2();
const LEG_TAG: &[u8; 8] = b"DNMEXIT1";
const FLAGS: suite::bundle::Flags = suite::bundle::Flags::OUTPUTS_DISABLED;
#[path = "leg.rs"]
pub(crate) mod leg;

#[path = "../../orchard_backend/src/action_wire.rs"]
mod action_wire;
