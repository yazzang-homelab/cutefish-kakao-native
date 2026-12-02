use aes_gcm::aead::{Aead, KeyInit};
use aes_gcm::{Aes128Gcm, Key, Nonce};
use anyhow::{anyhow, Context, Result};
use rand::RngCore;
use rsa::pkcs8::DecodePublicKey;
use rsa::{Oaep, RsaPublicKey};
use sha1::Sha1;

use crate::loco::packet::MAX_FRAME_SIZE;

const RSA_LOCO_HEADER: u32 = 16;
const AES_LOCO_HEADER: u32 = 3;
const AES_NONCE_LEN: usize = 12;

/// KakaoTalk V2SL RSA-2048 X.509 SPKI public key (used by SHIP/POST media upload servers).
const KAKAO_RSA_PUBLIC_KEY_DER_HEX: &str = "30820120300D06092A864886F70D01010105000382010D00308201080282010100A3B076E8C445851F19A670C231AAC6DB42EFD09717D06048A5CC56906CD1AB27B9DF37FFD5017E7C13A1405B5D1C3E4879A6A499D3C618A72472B0B50CA5EF1EF6EEA70369D9413FE662D8E2B479A9F72142EE70CEE6C2AD12045D52B25C4A204A28968E37F0BA6A49EE3EC9F2AC7A65184160F22F62C43A4067CD8D2A6F13D9B8298AB002763D236C9D1879D7FCE5B8FA910882B21E15247E0D0A24791308E51983614402E9FA03057C57E9E178B1CC39FE67288EFC461945CBCAA11D1FCC123E750B861F0D447EBE3C115F411A42DC95DDB21DA42774A5BCB1DDF7FA5F10628010C74F36F31C40EFCFE289FD81BABA44A6556A6C301210414B6023C3F46371020103";

pub struct V2slCipher {
    key_bytes: [u8; 16],
}

impl V2slCipher {
    pub fn new() -> Self {
        let mut key_bytes = [0u8; 16];
        rand::thread_rng().fill_bytes(&mut key_bytes);
        Self { key_bytes }
    }

    pub fn from_key(key_bytes: [u8; 16]) -> Self {
        Self { key_bytes }
    }

    pub fn build_handshake_packet(&self) -> Result<Vec<u8>> {
        let der = hex::decode(KAKAO_RSA_PUBLIC_KEY_DER_HEX)?;
        let pub_key =
            RsaPublicKey::from_public_key_der(&der).context("invalid Kakao RSA public key DER")?;
        let mut rng = rand::thread_rng();
        let padding = Oaep::new::<Sha1>();
        let encrypted_key = pub_key
            .encrypt(&mut rng, padding, &self.key_bytes)
            .context("RSA-OAEP encrypt failed")?;

        let body_len = encrypted_key.len() as u32;
        let mut pkt = Vec::with_capacity(12 + encrypted_key.len());
        pkt.extend_from_slice(&body_len.to_le_bytes());
        pkt.extend_from_slice(&RSA_LOCO_HEADER.to_le_bytes());
        pkt.extend_from_slice(&AES_LOCO_HEADER.to_le_bytes());
        pkt.extend_from_slice(&encrypted_key);
        Ok(pkt)
    }

    /// Encrypts plaintext into `[frame_len: u32 LE][12-byte nonce][ciphertext + 16-byte tag]`.
    pub fn encrypt_frame(&self, plaintext: &[u8]) -> Result<Vec<u8>> {
        let key = Key::<Aes128Gcm>::from_slice(&self.key_bytes);
        let cipher = Aes128Gcm::new(key);
        let mut nonce_bytes = [0u8; AES_NONCE_LEN];
        rand::thread_rng().fill_bytes(&mut nonce_bytes);
        let nonce = Nonce::from_slice(&nonce_bytes);
        let ciphertext = cipher
            .encrypt(nonce, plaintext)
            .map_err(|_| anyhow!("AES-128-GCM encrypt failed"))?;

        let frame_len = (AES_NONCE_LEN + ciphertext.len()) as u32;
        let mut out = Vec::with_capacity(4 + frame_len as usize);
        out.extend_from_slice(&frame_len.to_le_bytes());
        out.extend_from_slice(&nonce_bytes);
        out.extend_from_slice(&ciphertext);
        Ok(out)
    }

    /// Decrypts `[12-byte nonce][ciphertext + 16-byte tag]` (after the 4-byte length prefix).
    pub fn decrypt_payload(&self, payload: &[u8]) -> Result<Vec<u8>> {
        if payload.len() < AES_NONCE_LEN + 16 {
            return Err(anyhow!("V2SL frame payload too short: {}", payload.len()));
        }
        if payload.len() > MAX_FRAME_SIZE {
            return Err(anyhow!("V2SL frame exceeds max size"));
        }
        let key = Key::<Aes128Gcm>::from_slice(&self.key_bytes);
        let cipher = Aes128Gcm::new(key);
        let nonce = Nonce::from_slice(&payload[..AES_NONCE_LEN]);
        cipher
            .decrypt(nonce, &payload[AES_NONCE_LEN..])
            .map_err(|_| anyhow!("AES-128-GCM decrypt/auth failed"))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn handshake_packet_has_expected_268_byte_format() {
        let v2sl = V2slCipher::new();
        let pkt = v2sl.build_handshake_packet().unwrap();
        assert_eq!(pkt.len(), 268);
        assert_eq!(u32::from_le_bytes(pkt[0..4].try_into().unwrap()), 256);
        assert_eq!(u32::from_le_bytes(pkt[4..8].try_into().unwrap()), 16);
        assert_eq!(u32::from_le_bytes(pkt[8..12].try_into().unwrap()), 3);
    }

    #[test]
    fn aes_gcm_roundtrip_and_tamper_detection() {
        let v2sl = V2slCipher::from_key([7u8; 16]);
        let msg = "LOCO media payload test 한글 데이터".as_bytes();
        let mut framed = v2sl.encrypt_frame(msg).unwrap();
        let frame_len = u32::from_le_bytes(framed[0..4].try_into().unwrap()) as usize;
        assert_eq!(frame_len, framed.len() - 4);
        assert_eq!(v2sl.decrypt_payload(&framed[4..]).unwrap(), msg);

        // Tamper one byte in ciphertext
        let last = framed.len() - 1;
        framed[last] ^= 0xFF;
        assert!(v2sl.decrypt_payload(&framed[4..]).is_err());
    }
}
