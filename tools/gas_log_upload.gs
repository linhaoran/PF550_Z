/**
 * PF550_Z Write-Only BLE Log Upload Bridge (Optional Standalone Google Apps Script)
 * --------------------------------------------------------------------------------
 * Purpose:
 *   Lets the static GitHub Pages nRF52840 downloader (`tools/pf550_sync.html`)
 *   upload pulled `pf550_ble_*.json` files directly into your Google Drive folder
 *   (`中转/划船机/`) in one tap — while keeping your Private AI Coach Web App
 *   (`gas_wellness_sync.gs` + `CoachUI.html`) locked strictly to "Only myself".
 *
 * Security Architecture:
 *   - Strictly WRITE-ONLY: never reads or returns any reports or wellness data.
 *   - Token-gated: requires `UPLOAD_TOKEN` (>= 12 chars) in Script Properties.
 *   - Strict filename allowlist (`pf550_*.json|csv|log`) and 6 MB payload cap.
 *
 * Setup (~2 minutes):
 *   1. Open https://script.google.com -> New Project -> "PF550_Z Log Upload Bridge".
 *   2. Paste this file into Code.gs and save.
 *   3. Project Settings -> Script Properties -> Add:
 *        UPLOAD_TOKEN       = <your strong random token, >= 12 chars>
 *        UPLOAD_FOLDER_PATH = 中转/划船机   (optional, default: 中转/划船机)
 *   4. Deploy -> New deployment -> Web app:
 *        Execute as: Me
 *        Who has access: Anyone
 *   5. Copy the Web App URL and your UPLOAD_TOKEN into PF550_Z Sync ("☁️ 云端配置").
 */

const DEFAULT_UPLOAD_FOLDER = '中转/划船机';
const MAX_UPLOAD_BYTES = 6 * 1024 * 1024;

function doGet() {
  return jsonResp_({
    ok: true,
    service: 'PF550_Z Write-Only Upload Bridge',
    mode: 'write-only',
  });
}

function doPost(e) {
  try {
    const props = PropertiesService.getScriptProperties();
    const expectedToken = String(props.getProperty('UPLOAD_TOKEN') || '').trim();
    if (expectedToken.length < 12) {
      return jsonResp_({ ok: false, error: 'Server UPLOAD_TOKEN is not configured (>= 12 chars required).' });
    }

    const rawBody = e && e.postData && e.postData.contents ? String(e.postData.contents) : '';
    if (!rawBody) {
      return jsonResp_({ ok: false, error: 'Empty request body.' });
    }
    if (rawBody.length > MAX_UPLOAD_BYTES) {
      return jsonResp_({ ok: false, error: 'Payload exceeds 6 MB limit.' });
    }

    const req = JSON.parse(rawBody);
    if (!req || typeof req !== 'object' || Array.isArray(req)) {
      return jsonResp_({ ok: false, error: 'Request body must be a JSON object.' });
    }
    const providedToken = String(req.token || '').trim();
    if (!safeEqual_(providedToken, expectedToken)) {
      return jsonResp_({ ok: false, error: 'Invalid upload token.' });
    }

    const filename = String(req.filename || '').trim();
    if (filename.indexOf('..') >= 0 || !/^pf550_[a-zA-Z0-9._-]{3,100}\.(json|csv|log)$/.test(filename)) {
      return jsonResp_({ ok: false, error: 'Filename rejected by allowlist (must match pf550_*.json|csv|log).' });
    }

    const content = typeof req.content === 'string' ? req.content : JSON.stringify(req.content, null, 2);
    if (!content || content.length > MAX_UPLOAD_BYTES) {
      return jsonResp_({ ok: false, error: 'Invalid or oversized content.' });
    }
    if (/\.json$/i.test(filename)) {
      try { JSON.parse(content); } catch (je) {
        return jsonResp_({ ok: false, error: 'Uploaded .json content is not valid JSON.' });
      }
    }

    const folderPath = (props.getProperty('UPLOAD_FOLDER_PATH') || DEFAULT_UPLOAD_FOLDER).trim();
    const folder = ensureUploadFolder_(folderPath);
    const it = folder.getFilesByName(filename);
    const overwritten = it.hasNext();
    if (overwritten) {
      it.next().setContent(content);
    } else {
      folder.createFile(filename, content, MimeType.PLAIN_TEXT);
    }

    return jsonResp_({
      ok: true,
      folder: folderPath,
      filename: filename,
      bytes: content.length,
      overwritten: overwritten,
      updated_at: new Date().toISOString(),
    });
  } catch (err) {
    return jsonResp_({ ok: false, error: String(err && err.message ? err.message : err) });
  }
}

function safeEqual_(a, b) {
  if (a.length !== b.length) return false;
  let diff = 0;
  for (let i = 0; i < a.length; i++) {
    diff |= a.charCodeAt(i) ^ b.charCodeAt(i);
  }
  return diff === 0;
}

function ensureUploadFolder_(pathStr) {
  const parts = String(pathStr || '').split(/[\\/]+/).filter(Boolean);
  let cur = DriveApp.getRootFolder();
  parts.forEach(function (name) {
    const it = cur.getFoldersByName(name);
    cur = it.hasNext() ? it.next() : cur.createFolder(name);
  });
  return cur;
}

function jsonResp_(obj) {
  return ContentService.createTextOutput(JSON.stringify(obj)).setMimeType(ContentService.MimeType.JSON);
}
