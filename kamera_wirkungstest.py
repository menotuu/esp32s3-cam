#!/usr/bin/env python3
# Hi3510 / param.cgi – automatischer Wirkungstest
#
# Installation unter Windows:
#   py -m pip install requests opencv-python numpy
#
# Start:
#   py kamera_wirkungstest.py
#
# Das Skript testet nur Parameter, die getimageattr tatsächlich zurückliefert.
# Es vergleicht den RTSP-Bildstrom vor/nach jeder Änderung und setzt den
# jeweiligen ursprünglichen Wert anschließend zurück.

import csv
import getpass
import os
import re
import time
from urllib.parse import quote

import cv2
import numpy as np
import requests
from requests.auth import HTTPBasicAuth, HTTPDigestAuth

CAMERA_IP = "192.168.1.5"
CGI_URL = f"http://{CAMERA_IP}/web/cgi-bin/hi3510/param.cgi"
RTSP_PATH = "/11"
OUTPUT_DIR = "kamera_test_ergebnis"

# Testwerte sind Suchpunkte, keine garantierten Wertebereiche dieser Firmware.
TEST_VALUES = {
    "brightness": ["0", "25", "50", "75", "100"],
    "contrast": ["0", "12", "24", "50", "75", "100"],
    "saturation": ["0", "25", "50", "75", "97", "100"],
    "sharpness": ["0", "25", "50", "75", "100"],
    "hue": ["0", "25", "50", "75", "100"],
    "shutter": ["10", "100", "500", "1000", "2000", "4000", "10000"],
    "wdr": ["off", "on"],
    "wdrvalue": ["0", "15", "30", "50", "75", "100"],
    "night": ["off", "on"],
    "gc": ["0", "30", "90", "150", "255"],
    "ae": ["0", "1"],
    "targety": ["0", "35", "70", "100"],
    "noise": ["0", "1"],
    "gamma": ["0", "1", "2", "3"],
    "aemode": ["0", "1", "2"],
    "imgmode": ["0", "1"],
    "display_mode": ["0", "1"],
    "flip": ["off", "on"],
    "mirror": ["off", "on"],
}

def parse_parameters(text):
    found = {}
    # JavaScript-Antworten wie: var shutter="2000";
    js_pattern = r"""(?:var\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=\s*["']?([^;"'\s]+)["']?\s*;"""
    for key, value in re.findall(js_pattern, text):
        found[key] = value

    # CGI-Antworten wie: ...&-shutter=2000&-brightness=50
    for key, value in re.findall(r"(?:^|[&\r\n])-?([A-Za-z_][A-Za-z0-9_]*)=([^&\r\n]+)", text):
        found.setdefault(key, value.strip().strip("\"'"))
    return found

def cgi_request(session, command, parameter=None, value=None):
    params = [("cmd", command)]
    if parameter is not None:
        params.append((f"-{parameter}", str(value)))
    response = session.get(CGI_URL, params=params, timeout=10)
    response.raise_for_status()
    if "unauthorized" in response.text.lower():
        raise RuntimeError("Kamera meldet fehlende Berechtigung.")
    return response.text

def capture_average(rtsp_url):
    cap = cv2.VideoCapture(rtsp_url, cv2.CAP_FFMPEG)
    cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)
    if not cap.isOpened():
        cap.release()
        raise RuntimeError("RTSP-Stream nicht erreichbar. RTSP-Pfad/Anmeldung prüfen.")

    frames = []
    deadline = time.time() + 20
    try:
        while len(frames) < 10 and time.time() < deadline:
            ok, frame = cap.read()
            if ok and frame is not None:
                frames.append(cv2.resize(frame, (640, 360), interpolation=cv2.INTER_AREA))
            else:
                time.sleep(0.2)
    finally:
        cap.release()

    if len(frames) < 4:
        raise RuntimeError("Zu wenige RTSP-Bilder empfangen.")
    return np.mean(np.stack(frames).astype(np.float32), axis=0)

def image_metrics(image):
    img = np.clip(image, 0, 255).astype(np.uint8)
    gray = cv2.cvtColor(img, cv2.COLOR_BGR2GRAY)
    h, w = gray.shape
    roi = gray[int(h * 0.08):int(h * 0.92), int(w * 0.08):int(w * 0.92)]
    return {
        "helligkeit_mittel": float(np.mean(roi)),
        "kontrast_std": float(np.std(roi)),
        "farbanteil_std": float(np.mean(np.std(image, axis=2))),
    }

def main():
    print(f"Hi3510 Wirkungstest – {CAMERA_IP}")
    username = input("Kamera-Benutzername [admin]: ").strip() or "admin"
    password = getpass.getpass("Kamera-Passwort: ")
    auth_choice = input("HTTP-Authentifizierung Basic oder Digest? [Basic]: ").strip().lower()

    session = requests.Session()
    session.auth = HTTPDigestAuth(username, password) if auth_choice.startswith("d") else HTTPBasicAuth(username, password)

    rtsp_user = quote(username, safe="")
    rtsp_password = quote(password, safe="")
    rtsp_url = f"rtsp://{rtsp_user}:{rtsp_password}@{CAMERA_IP}:554{RTSP_PATH}"

    os.makedirs(OUTPUT_DIR, exist_ok=True)
    print("\nLese getimageattr ...")
    raw = cgi_request(session, "getimageattr")
    initial = parse_parameters(raw)
    if not initial:
        print("Unbekannte Antwort von getimageattr:")
        print(raw[:2000])
        raise SystemExit("Keine Parameter erkannt. Es wurden keine Änderungen vorgenommen.")

    print("\nVon getimageattr gelieferte Werte:")
    for key, value in initial.items():
        print(f"  {key} = {value}")

    selected = {key: values for key, values in TEST_VALUES.items() if key in initial}
    if not selected:
        raise SystemExit("Keiner der bekannten Testparameter wurde ausgelesen.")

    # Diese Werte werden absichtlich nur inventarisiert und nicht verändert:
    # flash_shutter, infraredstat, saradc_switch_value, lamp_mode,
    # ldc_enable und weitere unbekannte/hardwareabhängige Parameter.
    print("\nAutomatisch testbar:", ", ".join(selected))
    print("Nicht blind verändert werden unbekannte und hardwareabhängige Parameter.")
    print("Flip/Mirror drehen das Bild während des Tests gegebenenfalls um.")
    if input("\nTest starten? [j/N]: ").strip().lower() != "j":
        raise SystemExit("Abgebrochen; keine Einstellungen verändert.")

    print("\nNehme Referenzbilder auf ...")
    reference = capture_average(rtsp_url)
    cv2.imwrite(os.path.join(OUTPUT_DIR, "referenz.jpg"), reference)
    reference_metrics = image_metrics(reference)
    originals = {key: initial[key] for key in selected}
    results = []

    try:
        for key, values in selected.items():
            original = originals[key]
            print(f"\n== {key} (Ausgangswert: {original}) ==")
            for value in values:
                if str(value).lower() == str(original).lower():
                    continue

                try:
                    response_text = cgi_request(session, "setimageattr", key, value)
                    time.sleep(3)
                    test_image = capture_average(rtsp_url)
                    metrics = image_metrics(test_image)

                    delta = np.abs(test_image - reference)
                    mean_delta = float(np.mean(delta))
                    changed_pixels = float(np.mean(delta > 3.0) * 100.0)

                    readback = parse_parameters(cgi_request(session, "getimageattr")).get(key, "")
                    changed = mean_delta >= 1.0 or changed_pixels >= 1.0

                    row = {
                        "parameter": key,
                        "originalwert": original,
                        "testwert": value,
                        "ruecklesewert": readback,
                        "wert_gespeichert": str(readback).lower() == str(value).lower(),
                        "bildaenderung_erkannt": changed,
                        "pixel_delta_mittel": mean_delta,
                        "pixel_delta_prozent": changed_pixels,
                        **metrics,
                        "cgi_antwort": response_text.strip().replace("\n", " ")[:160],
                    }
                    results.append(row)

                    safe_value = re.sub(r"[^A-Za-z0-9_-]", "_", str(value))
                    cv2.imwrite(os.path.join(OUTPUT_DIR, f"{key}_{safe_value}.jpg"), test_image)
                    print(
                        f"  {value}: gespeichert={row['wert_gespeichert']}, "
                        f"Bildänderung={changed}, Pixel-Delta={mean_delta:.2f}"
                    )
                except Exception as error:
                    print(f"  {value}: FEHLER: {error}")
                    results.append({
                        "parameter": key, "originalwert": original,
                        "testwert": value, "fehler": str(error)
                    })
                finally:
                    # Nach jedem Einzelversuch den ursprünglichen Wert zurücksetzen.
                    cgi_request(session, "setimageattr", key, original)
                    time.sleep(2)

    except KeyboardInterrupt:
        print("\nAbbruch durch Benutzer.")
    finally:
        print("\nStelle alle ursprünglichen Testwerte wieder her ...")
        for key, original in originals.items():
            try:
                cgi_request(session, "setimageattr", key, original)
            except Exception as error:
                print(f"WARNUNG: {key}={original} konnte nicht zurückgesetzt werden: {error}")

    csv_file = os.path.join(OUTPUT_DIR, "ergebnisse.csv")
    if results:
        columns = sorted({column for row in results for column in row})
        with open(csv_file, "w", newline="", encoding="utf-8-sig") as file:
            writer = csv.DictWriter(file, fieldnames=columns, delimiter=";")
            writer.writeheader()
            writer.writerows(results)

    print("\nFertig.")
    print("Ergebnisse:", os.path.abspath(OUTPUT_DIR))
    print("CSV-Datei:", os.path.abspath(csv_file))
    print("Referenz- und Testbilder liegen ebenfalls im Ergebnisordner.")
    print("Hinweis: Bewegung, wechselndes Licht und Bildrauschen können Pixeländerungen verursachen.")

if __name__ == "__main__":
    main()
