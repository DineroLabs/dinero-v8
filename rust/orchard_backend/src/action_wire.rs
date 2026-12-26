//! Action fields shared by the historical, exit and new suites.
use super::suite::{
    note::{ExtractedNoteCommitment, Nullifier, TransmittedNoteCiphertext},
    primitives::redpallas::{self, SpendAuth},
    value::ValueCommitment,
    Action,
};
use crate::wire::{Reader, Status};

pub(crate) fn read_action(
    reader: &mut Reader,
) -> Result<Action<redpallas::Signature<SpendAuth>>, Status> {
    let cv = Option::<ValueCommitment>::from(ValueCommitment::from_bytes(&reader.array::<32>()?))
        .ok_or(Status::Encoding)?;
    let nf = Option::<Nullifier>::from(Nullifier::from_bytes(&reader.array::<32>()?))
        .ok_or(Status::Encoding)?;
    let rk = redpallas::VerificationKey::<SpendAuth>::try_from(reader.array::<32>()?)
        .map_err(|_| Status::Encoding)?;
    let cmx = Option::<ExtractedNoteCommitment>::from(ExtractedNoteCommitment::from_bytes(
        &reader.array::<32>()?,
    ))
    .ok_or(Status::Encoding)?;
    let encrypted_note = TransmittedNoteCiphertext {
        epk_bytes: reader.array::<32>()?,
        enc_ciphertext: zcash_note_encryption::note_bytes::NoteBytesData(reader.array::<580>()?),
        out_ciphertext: reader.array::<80>()?,
    };
    let signature = redpallas::Signature::<SpendAuth>::from(reader.array::<64>()?);
    Action::from_parts(nf, rk, cmx, encrypted_note, cv, signature).map_err(|_| Status::Encoding)
}

pub(crate) fn write_action_effect<T>(bytes: &mut Vec<u8>, action: &Action<T>) {
    bytes.extend_from_slice(&action.cv_net().to_bytes());
    bytes.extend_from_slice(&action.nullifier().to_bytes());
    let rk: [u8; 32] = action.rk().into();
    bytes.extend_from_slice(&rk);
    bytes.extend_from_slice(&action.cmx().to_bytes());
    let note = action.encrypted_note();
    bytes.extend_from_slice(&note.epk_bytes);
    bytes.extend_from_slice(&note.enc_ciphertext.0);
    bytes.extend_from_slice(&note.out_ciphertext);
}
