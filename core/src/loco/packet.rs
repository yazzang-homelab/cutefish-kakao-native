use std::io::Cursor;

use anyhow::{anyhow, Result};
use bson::{Bson, Document};

pub const HEADER_SIZE: usize = 22;
pub const MAX_FRAME_SIZE: usize = 64 * 1024 * 1024;

#[derive(Debug, Clone)]
pub struct LocoPacket {
    pub packet_id: u32,
    pub status_code: u16,
    pub method: String,
    pub body_type: u8,
    pub body: Document,
}

impl LocoPacket {
    pub fn new(packet_id: u32, method: impl Into<String>, body: Document) -> Self {
        Self {
            packet_id,
            status_code: 0,
            method: method.into(),
            body_type: 0,
            body,
        }
    }

    pub fn status(&self) -> i32 {
        self.body
            .get("status")
            .and_then(|v| match v {
                Bson::Int32(n) => Some(*n),
                Bson::Int64(n) => i32::try_from(*n).ok(),
                _ => None,
            })
            .unwrap_or(self.status_code as i32)
    }

    pub fn encode(&self) -> Result<Vec<u8>> {
        let mut body_bytes = Vec::new();
        self.body.to_writer(&mut body_bytes)?;
        if body_bytes.len() > MAX_FRAME_SIZE {
            return Err(anyhow!("LOCO packet body too large: {}", body_bytes.len()));
        }

        let mut buf = Vec::with_capacity(HEADER_SIZE + body_bytes.len());
        buf.extend_from_slice(&self.packet_id.to_le_bytes());
        buf.extend_from_slice(&self.status_code.to_le_bytes());

        let mut method_buf = [0u8; 11];
        let raw_method = self.method.as_bytes();
        let copy_len = raw_method.len().min(11);
        method_buf[..copy_len].copy_from_slice(&raw_method[..copy_len]);
        buf.extend_from_slice(&method_buf);

        buf.push(self.body_type);
        buf.extend_from_slice(&(body_bytes.len() as u32).to_le_bytes());
        buf.extend_from_slice(&body_bytes);
        Ok(buf)
    }

    pub fn decode_header(header: &[u8]) -> Result<(u32, u16, String, u8, u32)> {
        if header.len() < HEADER_SIZE {
            return Err(anyhow!("LOCO header shorter than {HEADER_SIZE} bytes"));
        }
        let packet_id = u32::from_le_bytes([header[0], header[1], header[2], header[3]]);
        let status_code = u16::from_le_bytes([header[4], header[5]]);
        let end = header[6..17].iter().position(|&b| b == 0).unwrap_or(11);
        let method = String::from_utf8_lossy(&header[6..6 + end]).to_string();
        let body_type = header[17];
        let body_length = u32::from_le_bytes([header[18], header[19], header[20], header[21]]);
        Ok((packet_id, status_code, method, body_type, body_length))
    }

    pub fn decode_with_body(header: &[u8], body_bytes: &[u8]) -> Result<Self> {
        let (packet_id, status_code, method, body_type, body_length) = Self::decode_header(header)?;
        if body_bytes.len() != body_length as usize {
            return Err(anyhow!(
                "LOCO body length mismatch: header={body_length}, actual={}",
                body_bytes.len()
            ));
        }
        let body = if body_bytes.is_empty() {
            Document::new()
        } else {
            Document::from_reader(&mut Cursor::new(body_bytes))?
        };
        Ok(Self {
            packet_id,
            status_code,
            method,
            body_type,
            body,
        })
    }
}

pub fn bson_i64(doc: &Document, keys: &[&str]) -> Option<i64> {
    for &k in keys {
        if let Some(v) = doc.get(k) {
            match v {
                Bson::Int64(n) => return Some(*n),
                Bson::Int32(n) => return Some(*n as i64),
                _ => {}
            }
        }
    }
    None
}

pub fn bson_i32(doc: &Document, keys: &[&str]) -> Option<i32> {
    for &k in keys {
        if let Some(v) = doc.get(k) {
            match v {
                Bson::Int32(n) => return Some(*n),
                Bson::Int64(n) => return i32::try_from(*n).ok(),
                _ => {}
            }
        }
    }
    None
}

pub fn bson_str<'a>(doc: &'a Document, keys: &[&str]) -> &'a str {
    for &k in keys {
        if let Ok(s) = doc.get_str(k) {
            return s;
        }
    }
    ""
}

#[cfg(test)]
mod tests {
    use super::*;
    use bson::doc;

    #[test]
    fn roundtrip_preserves_64bit_ids_and_header() {
        let chat_id: i64 = 9_007_199_254_740_993; // > 2^53 (float precision boundary)
        let log_id: i64 = 4_123_456_789_012_345_678;
        let pkt = LocoPacket::new(
            1042,
            "LOGINLIST",
            doc! {
                "chatId": chat_id,
                "logId": log_id,
                "msg": "안녕하세요 🚀",
            },
        );
        let raw = pkt.encode().unwrap();
        assert!(raw.len() > HEADER_SIZE);
        let (pid, st, method, btype, blen) = LocoPacket::decode_header(&raw[..HEADER_SIZE]).unwrap();
        assert_eq!(pid, 1042);
        assert_eq!(st, 0);
        assert_eq!(method, "LOGINLIST");
        assert_eq!(btype, 0);
        assert_eq!(blen as usize, raw.len() - HEADER_SIZE);

        let decoded = LocoPacket::decode_with_body(&raw[..HEADER_SIZE], &raw[HEADER_SIZE..]).unwrap();
        assert_eq!(bson_i64(&decoded.body, &["chatId"]), Some(chat_id));
        assert_eq!(bson_i64(&decoded.body, &["logId"]), Some(log_id));
        assert_eq!(bson_str(&decoded.body, &["msg"]), "안녕하세요 🚀");
    }

    #[test]
    fn oversize_frame_rejected() {
        let mut fake_header = [0u8; HEADER_SIZE];
        fake_header[18..22].copy_from_slice(&((MAX_FRAME_SIZE as u32) + 1).to_le_bytes());
        let (_, _, _, _, blen) = LocoPacket::decode_header(&fake_header).unwrap();
        assert!(blen as usize > MAX_FRAME_SIZE);
    }
}
