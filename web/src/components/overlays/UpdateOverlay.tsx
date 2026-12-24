import { useState, useRef, useEffect } from "react";
import { useTranslation } from "react-i18next";
import { ESPLoader, Transport } from "esptool-js";
import {
  ArrowUpTrayIcon,
  CheckBadgeIcon,
  CheckCircleIcon,
  ChevronDownIcon,
  CpuChipIcon,
  ExclamationTriangleIcon,
  LinkIcon,
  XMarkIcon,
} from "@heroicons/react/24/outline";
import { getErrorMessage } from "../../lib/utils";
import {
  boardUrl,
  formatPublicKeyFingerprint,
  matchesDetectedFlashSize,
  PINNED_FIRMWARE_KEY,
  sha256Hex,
  verifyBinary,
  type FirmwareBoard,
  type FirmwareManifest,
} from "../../services/firmware/manifest";
import {
  loadServedManifest,
  recordInstalledFirmwareTag,
  type ManifestTrust,
} from "../../services/firmware/manifestFetch";
import {
  formatImageSize,
  inspectLocalImage,
  type LocalImageProblem,
} from "../../services/firmware/image";

// Status enum
const UpdateStatus = {
  IDLE: 'Idle',
  REQUESTING_PORT: 'Requesting serial port...',
  SYNCING: 'Syncing with chip...',
  CONNECTED: 'Connected',
  DOWNLOADING: 'Downloading firmware...',
  FLASHING: 'Flashing firmware...',
  COMPLETE: 'Flash complete',
  DISCONNECTED: 'Disconnected',
  ERROR: 'Error',
} as const;

// One firmware image per board. public/firmware/manifest.json is written at
// build time by scripts/fetch-firmware.mjs, which verifies the ML-DSA-65
// signature before writing. The app verifies it again on load (see
// services/firmware/manifestFetch.ts): the build output lives on the web server
// it was downloaded from, so a tampered host must not be able to swap a binary in.

interface LocalImage {
  name: string;
  bytes: Uint8Array;
  size: number;
  sha256: string;
  /** Flash size the image was merged for; null when the header has no known code. */
  declaredFlashSize: string | null;
}

const LOCAL_IMAGE_PROBLEMS: Record<LocalImageProblem, string> = {
  "too-small": "update.localTooSmall",
  "not-an-image": "update.localNotImage",
  "app-only": "update.localAppOnly",
};

interface UpdateOverlayProps {
  onChangeOverlay: (overlay: string | null) => void;
}

const BUSY_STATUSES: string[] = [
  UpdateStatus.REQUESTING_PORT,
  UpdateStatus.SYNCING,
  UpdateStatus.DOWNLOADING,
  UpdateStatus.FLASHING,
];

export default function UpdateController({ onChangeOverlay }: UpdateOverlayProps) {
  const { t } = useTranslation();
  const [connected, setConnected] = useState(false);
  const [status, setStatus] = useState<string>(UpdateStatus.IDLE);
  const [progress, setProgress] = useState(0);
  const [error, setError] = useState<string | null>(null);
  const [manifest, setManifest] = useState<FirmwareManifest | null>(null);
  const [selectedBoard, setSelectedBoard] = useState<FirmwareBoard | null>(null);
  // Signature state of the served manifest: "pending" until loaded, then "ok",
  // "unavailable" (the document could not be fetched at all: offline, 404, a
  // proxy) or "rejected" (fetched, but the shape or signature failed). Only the
  // last one is a security finding, so only it gets the red badge; the first
  // two leave `manifest` null, so no binary can be picked or flashed.
  const [manifestTrust, setManifestTrust] = useState<"pending" | ManifestTrust>("pending");
  // Bumped by the retry button to re-run the manifest load.
  const [manifestAttempt, setManifestAttempt] = useState(0);
  // Set after the user explicitly accepts a signed manifest older than the
  // firmware already installed from this app.
  const [allowDowngrade, setAllowDowngrade] = useState(false);
  const [rollbackBlocked, setRollbackBlocked] = useState(false);
  // Set when the chip's flash size could not be read, so the board/image match
  // is unverified. Shown rather than swallowed: the flash-size gate is the only
  // thing standing between a wrong pick and a rewritten partition table.
  const [flashSizeWarning, setFlashSizeWarning] = useState<string | null>(null);
  // A firmware file the user picked from their own disk. Mutually exclusive with
  // `selectedBoard`: either the app flashes a signed release image or a file the
  // user vouches for. Never persisted, and cleared after a successful write, so
  // no weaker state is left behind for the next update.
  const [localImage, setLocalImage] = useState<LocalImage | null>(null);
  const [localImageError, setLocalImageError] = useState<string | null>(null);

  const esploaderRef = useRef<ESPLoader | null>(null);
  const transportRef = useRef<Transport | null>(null);
  // Both write paths and connect are re-entrant from a double click or a held
  // Enter key; `status` only updates after a render, so the guard is a ref.
  const busyRef = useRef(false);


  useEffect(() => {
    let cancelled = false;
    setManifestTrust("pending");
    setRollbackBlocked(false);
    (async () => {
      const result = await loadServedManifest(fetch, undefined, undefined, { allowDowngrade });
      if (cancelled) return;
      if (result.trust === "ok") {
        setManifest(result.manifest);
        setManifestTrust("ok");
        setError(null);
        return;
      }
      setManifest(null);
      setManifestTrust(result.trust);
      setRollbackBlocked(result.trust === "rejected" && result.rollback === true);
      setError(result.error);
    })();
    return () => { cancelled = true; };
  }, [manifestAttempt, allowDowngrade]);

  // Connect to ESP32
  const connect = async () => {
    if (busyRef.current) return;
    busyRef.current = true;
    try {
      setError(null);
      setStatus(UpdateStatus.REQUESTING_PORT);
      const port = await navigator.serial.requestPort({});
      transportRef.current = new Transport(port, true);

      // This esptool-js version's LoaderOptions requires `romBaudrate`, which this
      // pre-existing call never provided (esptool-js runs with it undefined at runtime,
      // same as before this conversion) — preserved as-is rather than guessing a value
      // for hardware-flashing config.
      // @ts-expect-error
      const loader = new ESPLoader({
        transport: transportRef.current,
        baudrate: 460800,
        terminal: {
          clean: () => { },
          writeLine: console.log,
          write: console.log,
        },
      });

      setStatus(UpdateStatus.SYNCING);
      const chip = await loader.main(); // Official esptool-js call
      esploaderRef.current = loader;

      setStatus(`${UpdateStatus.CONNECTED} to ${chip}`);
      setConnected(true);
    } catch (err: unknown) {
      console.error(getErrorMessage(err));
      setStatus(`${UpdateStatus.ERROR}: ${getErrorMessage(err)}`);
    } finally {
      busyRef.current = false;
    }
  };

  // Flash firmware from URL
  const flashFirmware = async () => {
    if (busyRef.current) return;
    busyRef.current = true;
    try {
      if (!esploaderRef.current) throw new Error("Device not connected");
      if (!selectedBoard) throw new Error("Select a board first");
      setError(null);
      if (!manifest) throw new Error("Firmware list is not verified");

      setStatus(UpdateStatus.DOWNLOADING);
      const result = await fetch(boardUrl(manifest.tag, selectedBoard));
      if (!result.ok) throw new Error("Failed to download firmware");

      const raw = new Uint8Array(await result.arrayBuffer());
      // Second gate: the bytes on disk are checked against the signed manifest
      // entry right before esptool writes them.
      await verifyBinary(raw, selectedBoard);

      // The image is merged with --flash_size from its asset name, so a wrong
      // board pick does not fail loudly: it rewrites the partition table for the
      // wrong chip. Checked here rather than on connect so the board chosen
      // after connecting is covered too.
      await assertFlashSizeMatches(selectedBoard.flashSize, raw.length);

      const binaryStr = esploaderRef.current.ui8ToBstr(raw);

      console.log(`Firmware size: ${binaryStr.length} bytes`);

      setStatus(UpdateStatus.FLASHING);
      setProgress(0);

      // This esptool-js version's FlashOptions also requires `flashMode`/`flashFreq`,
      // which this pre-existing call never provided — preserved as-is, same reasoning
      // as the ESPLoader options above.
      // @ts-expect-error
      await esploaderRef.current.writeFlash({
        fileArray: [{ data: binaryStr, address: 0x00000 }],
        flashSize: selectedBoard.flashSize,
        eraseAll: false,
        compress: true,
        reportProgress: (_: number, written: number, total: number) =>
          setProgress(Math.round((written / total) * 100)),
      });
      await esploaderRef.current.after();
      recordInstalledFirmwareTag(manifest.tag);

      setStatus(UpdateStatus.COMPLETE);
      setProgress(100);
    } catch (err: unknown) {
      console.log(getErrorMessage(err));
      setStatus(`${UpdateStatus.ERROR}: ${getErrorMessage(err)}`);
    } finally {
      busyRef.current = false;
    }
  };

  // Shared by both write paths. esptool-js's getFlashSize() reports kilobytes and
  // cannot identify every part, so "could not read" is surfaced instead of being
  // treated as a match. A mismatch throws, and the caller aborts before writing.
  const assertFlashSizeMatches = async (declaredFlashSize: string | null, imageBytes: number) => {
    setFlashSizeWarning(null);
    let detectedKb: number | undefined;
    try {
      detectedKb = await esploaderRef.current?.getFlashSize();
    } catch (err) {
      console.warn("Could not read the board's flash size", err);
    }
    if (typeof detectedKb !== "number" || detectedKb <= 0) {
      setFlashSizeWarning(t('update.flashSizeUnknown'));
      return;
    }
    const detected = `${detectedKb / 1024}MB`;
    if (declaredFlashSize && !matchesDetectedFlashSize(declaredFlashSize, detectedKb)) {
      await disconnect();
      throw new Error(t('update.flashSizeMismatch', { expected: declaredFlashSize, detected }));
    }
    if (imageBytes > detectedKb * 1024) {
      await disconnect();
      throw new Error(t('update.imageTooLarge', {
        size: formatImageSize(imageBytes),
        detected,
      }));
    }
  };

  // Reads a file the user picked. The structural checks run before anything is
  // armed, so a wrong file never reaches writeFlash.
  const chooseLocalFile = async (file: File | undefined) => {
    setError(null);
    setLocalImage(null);
    setLocalImageError(null);
    if (!file) return;
    try {
      const bytes = new Uint8Array(await file.arrayBuffer());
      const inspection = inspectLocalImage(bytes);
      if (!inspection.ok) {
        setSelectedBoard(null);
        setLocalImageError(t(LOCAL_IMAGE_PROBLEMS[inspection.problem]));
        return;
      }
      const sha256 = await sha256Hex(bytes);
      setSelectedBoard(null);
      setLocalImage({
        name: file.name,
        bytes,
        size: inspection.size,
        sha256,
        declaredFlashSize: inspection.declaredFlashSize,
      });
    } catch (err: unknown) {
      setLocalImageError(getErrorMessage(err));
    }
  };

  // Writes the picked file. There is no signature to check here: the user chose
  // this file, so the app only guards against writing the wrong thing.
  const flashLocalImage = async () => {
    if (busyRef.current) return;
    busyRef.current = true;
    try {
      const loader = esploaderRef.current;
      if (!loader) throw new Error("Device not connected");
      if (!localImage) throw new Error("Choose a firmware file first");
      setError(null);

      await assertFlashSizeMatches(localImage.declaredFlashSize, localImage.size);

      setStatus(UpdateStatus.FLASHING);
      setProgress(0);

      await loader.writeFlash({
        fileArray: [{ data: loader.ui8ToBstr(localImage.bytes), address: 0x00000 }],
        // A declared size also enables esptool's own "does it fit" check.
        flashSize: localImage.declaredFlashSize ?? "keep",
        flashMode: "keep",
        flashFreq: "keep",
        eraseAll: false,
        compress: true,
        reportProgress: (_: number, written: number, total: number) =>
          setProgress(Math.round((written / total) * 100)),
      });
      await loader.after();

      setStatus(UpdateStatus.COMPLETE);
      setProgress(100);
      setLocalImage(null);
    } catch (err: unknown) {
      console.log(getErrorMessage(err));
      setStatus(`${UpdateStatus.ERROR}: ${getErrorMessage(err)}`);
    } finally {
      busyRef.current = false;
    }
  };

  // Disconnect device
  const disconnect = async () => {
    if (transportRef.current) await transportRef.current.disconnect();
    transportRef.current = null;
    esploaderRef.current = null;
    setConnected(false);
    setStatus(UpdateStatus.DISCONNECTED);
    setProgress(0);
  };

  const busy = BUSY_STATUSES.includes(status);
  const complete = status === UpdateStatus.COMPLETE;
  const isFlashing = status === UpdateStatus.DOWNLOADING || status === UpdateStatus.FLASHING;
  const statusError = status.startsWith(UpdateStatus.ERROR)
    ? status.slice(UpdateStatus.ERROR.length + 2)
    : null;
  const shownError = error ?? statusError;
  // esptool reports the chip name in the status string ("Connected to ESP32-S3")
  const chipName = status.startsWith(`${UpdateStatus.CONNECTED} to `)
    ? status.slice(`${UpdateStatus.CONNECTED} to `.length)
    : null;

  const phase = busy
    ? isFlashing ? t('update.stateBusy') : t('update.stateConnecting')
    : shownError
      ? t('update.stateError')
      : complete
        ? t('update.stateComplete')
        : connected
          ? t('update.stateConnected')
          : status === UpdateStatus.DISCONNECTED
            ? t('update.stateDisconnected')
            : t('update.stateIdle');

  const toneClass = shownError
    ? "bg-secondary shadow-[0_0_8px_var(--glow-secondary)]"
    : complete || connected
      ? "bg-primary shadow-[0_0_8px_var(--glow-primary)]"
      : busy
        ? "bg-blueish shadow-[0_0_8px_var(--glow-blueish)]"
        : "bg-graphite";

  const canClose = !busy;
  // Either source counts as "an image is chosen": a signed release board, or a
  // file the user picked from their own disk.
  const sourceChosen = selectedBoard !== null || localImage !== null;
  const primaryDisabled = busy
    || (!connected && !sourceChosen)
    || (connected && !complete && !sourceChosen);
  const primaryLabel = complete
    ? t('update.done')
    : connected
      ? t('update.write')
      : t('update.connect');
  const primaryAction = complete
    ? () => onChangeOverlay(null)
    : connected
      ? (localImage ? flashLocalImage : flashFirmware)
      : connect;

  const steps = [
    {
      label: localImage ? t('update.stepFile') : t('update.stepBoard'),
      done: sourceChosen,
      current: !sourceChosen,
    },
    {
      label: t('update.stepConnect'),
      done: connected,
      current: selectedBoard !== null && !connected,
    },
    {
      label: t('update.stepWrite'),
      done: complete,
      current: connected && !complete,
    },
  ];

  return (
    <div
      className="fixed inset-0 bg-background/85 backdrop-blur-sm flex flex-col justify-center items-center z-[9999] p-4"
      onClick={() => { if (canClose) onChangeOverlay(null); }}
    >
      <div
        className="w-full max-w-2xl overflow-hidden rounded-xl border border-ash bg-ink shadow-panel"
        onClick={(e) => e.stopPropagation()}
      >
        {/* Header */}
        <div className="flex h-14 items-center justify-between gap-4 border-b border-ash bg-face px-5">
          <div className="flex min-w-0 items-center gap-2.5">
            <CpuChipIcon className="h-5 w-5 shrink-0 text-dust" />
            <span className="truncate font-display text-lg font-semibold text-text">{t('update.title')}</span>
          </div>
          <div className="flex shrink-0 items-center gap-2">
            {manifest && (
              <span className="rounded-full border border-ash bg-well px-2.5 py-1 font-header text-xs text-dust">
                {t('update.firmwareTag', { tag: manifest.tag })}
              </span>
            )}
            {manifestTrust === "ok" && (
              <span
                className="inline-flex items-center gap-1 rounded-full border border-primary/40 bg-primary/10 px-2.5 py-1 font-header text-xs text-primary"
                title={t('update.signatureKey', { fingerprint: formatPublicKeyFingerprint(PINNED_FIRMWARE_KEY) })}
              >
                <CheckBadgeIcon className="h-3.5 w-3.5" />
                {t('update.signatureOk')}
              </span>
            )}
            {manifestTrust === "rejected" && (
              <span className="rounded-full border border-secondary/50 bg-secondary/10 px-2.5 py-1 font-header text-xs text-secondary">
                {rollbackBlocked ? t('update.rollbackBlocked') : t('update.signatureBad')}
              </span>
            )}
            {manifestTrust === "unavailable" && (
              <span className="rounded-full border border-ash bg-well px-2.5 py-1 font-header text-xs text-dust">
                {t('update.signatureUnavailable')}
              </span>
            )}
            <button
              type="button"
              onClick={() => onChangeOverlay(null)}
              disabled={!canClose}
              aria-label={t('common.close')}
              className="flex h-8 w-8 items-center justify-center rounded-md border border-transparent text-dust transition-colors hover:border-ash hover:bg-ash/40 hover:text-text disabled:cursor-not-allowed disabled:opacity-40 cursor-pointer"
            >
              <XMarkIcon className="h-4 w-4" />
            </button>
          </div>
        </div>

        {/* Body */}
        <div className="flex flex-col gap-4 p-5 md:p-6">
          {/* Three real steps: pick the board, connect over USB, write */}
          <div className="grid grid-cols-3 gap-px overflow-hidden rounded-lg border border-ash bg-ash">
            {steps.map((step, i) => (
              <div
                key={step.label}
                aria-current={step.current ? "step" : undefined}
                className={`flex items-center gap-2 bg-ink px-3 py-2 ${
                  step.current ? "text-text" : step.done ? "text-dust" : "text-graphite"
                }`}
              >
                <span className={`font-display text-xs ${step.done ? "text-primary" : "text-graphite"}`}>
                  0{i + 1}
                </span>
                <span className="truncate font-header text-xs">{step.label}</span>
                {step.done ? (
                  <CheckCircleIcon className="ml-auto h-3.5 w-3.5 shrink-0 text-primary" />
                ) : step.current ? (
                  <span className="ml-auto h-1.5 w-1.5 shrink-0 rounded-full bg-primary animate-statusBreathe" />
                ) : null}
              </div>
            ))}
          </div>

          {/* Board picker */}
          <label className="block">
            <span className="font-body text-xs font-medium text-dust">
              {t('update.boardLabel')}
            </span>
            <div className="relative mt-1.5">
              <select
                value={selectedBoard?.file ?? ""}
                onChange={(e) => {
                  const board = manifest?.boards.find((b) => b.file === e.target.value) ?? null;
                  // One source at a time: picking a release board drops any local file.
                  setLocalImage(null);
                  setLocalImageError(null);
                  setSelectedBoard(board);
                }}
                disabled={busy || !manifest}
                className="h-10 w-full appearance-none rounded-md border border-ash bg-well px-3 pr-9 font-header text-sm text-text outline-none transition-colors focus:border-primary/60 disabled:cursor-not-allowed disabled:opacity-60 cursor-pointer"
              >
                <option value="" disabled>
                  {manifest
                    ? t('update.selectBoard')
                    : manifestTrust === "pending"
                      ? t('update.loadingManifest')
                    : manifestTrust === "unavailable"
                      ? t('update.manifestUnavailable')
                      : rollbackBlocked
                        ? t('update.manifestOlder')
                        : t('update.manifestUnverified')}
                </option>
                {manifest?.boards.map((board) => (
                  <option key={board.file} value={board.file}>
                    {board.label}
                  </option>
                ))}
              </select>
              <ChevronDownIcon className="pointer-events-none absolute right-3 top-1/2 h-4 w-4 -translate-y-1/2 text-dust" />
            </div>
            {/* A fetch failure is not a verdict on the firmware source, and it is
                the one failure a retry can fix. A rejected signature cannot. */}
            {manifestTrust === "unavailable" && (
              <button
                type="button"
                onClick={() => setManifestAttempt((attempt) => attempt + 1)}
                disabled={busy}
                className="mt-1.5 rounded-md border border-ash px-2.5 py-1 font-header text-xs text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 cursor-pointer"
              >
                {t('update.manifestRetry')}
              </button>
            )}
            {rollbackBlocked && (
              <button
                type="button"
                onClick={() => setAllowDowngrade(true)}
                disabled={busy}
                className="mt-1.5 rounded-md border border-ash px-2.5 py-1 font-header text-xs text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 cursor-pointer"
              >
                {t('update.rollbackOverride')}
              </button>
            )}
          </label>

          {/* Local file: for images the user built themselves. The release list only
              offers signed images, so this is a second, clearly separate source
              rather than a way to weaken verification of the first one. */}
          <div className="rounded-lg border border-ash bg-well/40 p-3.5">
            <div className="flex items-start justify-between gap-3">
              <span className="font-body text-xs font-medium text-dust">
                {t('update.localTitle')}
              </span>
              <label
                className={`shrink-0 rounded-md border border-ash px-2.5 py-1 font-header text-xs text-text transition-colors hover:bg-ash/60 ${busy ? "cursor-not-allowed opacity-40" : "cursor-pointer"
                  }`}
              >
                {t('update.localPick')}
                <input
                  type="file"
                  accept=".bin"
                  disabled={busy}
                  className="sr-only"
                  onChange={(e) => {
                    const file = e.target.files?.[0];
                    // Reset the native control: the bytes live in state, and a filled-in
                    // input would suggest something is still armed after a flash.
                    e.target.value = "";
                    void chooseLocalFile(file);
                  }}
                />
              </label>
            </div>
            <p className="mt-1.5 text-xs leading-relaxed text-graphite">{t('update.localHint')}</p>
            {localImageError && (
              <p className="mt-2 font-header text-xs leading-relaxed text-secondary">{localImageError}</p>
            )}
            {localImage && (
              <dl className="mt-2 grid grid-cols-[auto_1fr] gap-x-3 gap-y-1 font-header text-xs">
                <dt className="text-graphite">{t('update.localName')}</dt>
                <dd className="break-all text-text/90">{localImage.name}</dd>
                <dt className="text-graphite">{t('update.localSize')}</dt>
                <dd className="text-dust">{formatImageSize(localImage.size)}</dd>
                <dt className="text-graphite">{t('update.localFlashSize')}</dt>
                <dd className="text-dust">
                  {localImage.declaredFlashSize ?? t('update.localFlashSizeUnknown')}
                </dd>
                <dt className="text-graphite">SHA-256</dt>
                <dd className="break-all text-dust">{localImage.sha256}</dd>
              </dl>
            )}
          </div>

          {/* Status readout */}
          <div className="flex items-center justify-between gap-3 rounded-lg border border-ash bg-well/50 px-3.5 py-2.5">
            <span className="flex min-w-0 items-center gap-2">
              <span className={`h-1.5 w-1.5 shrink-0 rounded-full ${toneClass} ${busy ? "animate-statusBreathe" : ""}`} />
              <span className="truncate font-header text-xs text-text/90">{phase}</span>
            </span>
            {chipName && <span className="shrink-0 font-header text-xs text-dust">{chipName}</span>}
          </div>

          {(busy || complete) && (
            <div>
              <div className="mb-1.5 flex items-center justify-between font-header text-xs text-dust">
                <span>{t('update.progress')}</span>
                <span>{progress}%</span>
              </div>
              <div className="h-1 overflow-hidden rounded-full bg-ash">
                <div
                  className="h-full rounded-full bg-primary transition-[width] duration-200"
                  style={{ width: `${progress}%` }}
                />
              </div>
            </div>
          )}

          {!connected && !shownError && (
            <div className="rounded-lg border border-ash bg-well/60 p-3.5">
              <div className="mb-1 flex items-center gap-2 font-body text-xs font-medium text-dust">
                <CpuChipIcon className="h-3.5 w-3.5" />
                {t('update.enterBootMode')}
              </div>
              <p className="text-xs leading-relaxed text-dust">{t('update.pairingInstructions')}</p>
            </div>
          )}

          {/* What the signature does and does not prove: see PQC_PLAN.md, batch 4. */}
          <p className="font-header text-xs leading-relaxed text-graphite">
            {t('update.signatureScope')}
          </p>

          {flashSizeWarning && (
            <p className="font-header text-xs leading-relaxed text-dust">{flashSizeWarning}</p>
          )}

          {shownError && (
            <div className="flex items-start gap-2.5 rounded-lg border border-secondary/50 bg-secondary/10 px-3.5 py-3 text-secondary">
              <ExclamationTriangleIcon className="mt-px h-4 w-4 shrink-0" />
              <div className="min-w-0">
                <div className="text-xs font-semibold">{t('update.errorTitle')}</div>
                <div className="mt-0.5 break-words font-header text-xs leading-relaxed text-secondary/90">
                  {shownError}
                </div>
              </div>
            </div>
          )}

          {complete && (
            <div className="flex items-start gap-2.5 rounded-lg border border-primary/40 bg-primary/10 px-3.5 py-3 text-primary">
              <CheckCircleIcon className="mt-px h-4 w-4 shrink-0" />
              <span className="text-xs leading-relaxed">{t('update.success')}</span>
            </div>
          )}
        </div>

        {/* Footer */}
        <div className="flex items-center justify-between gap-3 border-t border-ash bg-face px-5 py-3">
          <span className="min-w-0 truncate font-header text-xs text-dust">
            {localImage?.name
              ?? selectedBoard?.label
              ?? (complete ? "" : t('update.noBoardSelected'))}
          </span>
          <div className="flex shrink-0 items-center gap-2">
            {connected && !complete && (
              <button
                type="button"
                onClick={() => void disconnect()}
                disabled={busy}
                className="rounded-md border border-ash px-3 py-2 text-xs font-medium text-text transition-colors hover:bg-ash/60 disabled:cursor-not-allowed disabled:opacity-40 cursor-pointer"
              >
                {t('update.disconnect')}
              </button>
            )}
            <button
              type="button"
              onClick={() => void primaryAction()}
              disabled={primaryDisabled}
              className="inline-flex items-center gap-2 rounded-md bg-primary px-4 py-2 text-sm font-semibold text-white transition-colors hover:bg-primary/85 disabled:cursor-not-allowed disabled:bg-ash disabled:text-dust cursor-pointer"
            >
              {complete ? (
                <CheckCircleIcon className="h-4 w-4" />
              ) : connected ? (
                <ArrowUpTrayIcon className="h-4 w-4" />
              ) : (
                <LinkIcon className="h-4 w-4" />
              )}
              {primaryLabel}
            </button>
          </div>
        </div>
      </div>
    </div>
  );
}
