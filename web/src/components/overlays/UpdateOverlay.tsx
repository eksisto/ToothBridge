import { useState, useRef, useEffect } from "react";
import { useTranslation } from "react-i18next";
import { ESPLoader, Transport } from "esptool-js";
import {
  ArrowUpTrayIcon,
  CheckCircleIcon,
  ChevronDownIcon,
  CpuChipIcon,
  ExclamationTriangleIcon,
  LinkIcon,
  XMarkIcon,
} from "@heroicons/react/24/outline";
import { getErrorMessage } from "../../lib/utils";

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

// One firmware image from the latest GitHub release. The list is written to
// public/firmware/manifest.json at build time by scripts/fetch-firmware.mjs.
interface FirmwareBoard {
  label: string;
  url: string;
  flashSize: string;
}

interface FirmwareManifest {
  tag: string;
  boards: FirmwareBoard[];
}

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

  const esploaderRef = useRef<ESPLoader | null>(null);
  const transportRef = useRef<Transport | null>(null);


  useEffect(() => {
    fetch("/firmware/manifest.json")
      .then((res) => {
        if (!res.ok) throw new Error(`Failed to load firmware list (${res.status})`);
        return res.json() as Promise<FirmwareManifest>;
      })
      .then(setManifest)
      .catch((err: unknown) => setError(getErrorMessage(err)));
  }, []);

  // Connect to ESP32
  const connect = async () => {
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
      console.error(err);
      setStatus(`${UpdateStatus.ERROR}: ${getErrorMessage(err)}`);
    }
  };

  // Flash firmware from URL
  const flashFirmware = async () => {
    try {
      if (!esploaderRef.current) throw new Error("Device not connected");
      if (!selectedBoard) throw new Error("Select a board first");
      setError(null);

      setStatus(UpdateStatus.DOWNLOADING);
      const result = await fetch(selectedBoard.url);
      if (!result.ok) throw new Error("Failed to download firmware");

      const arrayBuffer = await result.arrayBuffer();
      const binaryStr = esploaderRef.current.ui8ToBstr(new Uint8Array(arrayBuffer));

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

      setStatus(UpdateStatus.COMPLETE);
      setProgress(100);
    } catch (err: unknown) {
      console.log(err);
      setStatus(`${UpdateStatus.ERROR}: ${getErrorMessage(err)}`);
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
    ? "bg-secondary shadow-[0_0_8px_rgba(221,64,88,0.7)]"
    : complete || connected
      ? "bg-primary shadow-[0_0_8px_rgba(0,168,120,0.7)]"
      : busy
        ? "bg-blueish shadow-[0_0_8px_rgba(111,166,255,0.7)]"
        : "bg-graphite";

  const canClose = !busy;
  const primaryDisabled = busy
    || (!connected && !selectedBoard)
    || (connected && !complete && !selectedBoard);
  const primaryLabel = complete
    ? t('update.done')
    : connected
      ? t('update.write')
      : t('update.connect');
  const primaryAction = complete ? () => onChangeOverlay(null) : connected ? flashFirmware : connect;

  const steps = [
    {
      label: t('update.stepBoard'),
      done: selectedBoard !== null,
      current: selectedBoard === null,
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
              <span className="rounded-full border border-ash bg-well px-2.5 py-1 font-header text-[11px] text-dust">
                {t('update.firmwareTag', { tag: manifest.tag })}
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
                <span className={`font-display text-[10px] ${step.done ? "text-primary" : "text-graphite"}`}>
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
            <span className="font-display text-[10px] uppercase tracking-[0.16em] text-dust">
              {t('update.boardLabel')}
            </span>
            <div className="relative mt-1.5">
              <select
                value={selectedBoard?.url ?? ""}
                onChange={(e) => {
                  const board = manifest?.boards.find((b) => b.url === e.target.value) ?? null;
                  setSelectedBoard(board);
                }}
                disabled={busy || !manifest}
                className="h-10 w-full appearance-none rounded-md border border-ash bg-well px-3 pr-9 font-header text-sm text-text outline-none transition-colors focus:border-primary/60 disabled:cursor-not-allowed disabled:opacity-60 cursor-pointer"
              >
                <option value="" disabled>
                  {manifest ? t('update.selectBoard') : t('update.loadingManifest')}
                </option>
                {manifest?.boards.map((board) => (
                  <option key={board.url} value={board.url}>
                    {board.label}
                  </option>
                ))}
              </select>
              <ChevronDownIcon className="pointer-events-none absolute right-3 top-1/2 h-4 w-4 -translate-y-1/2 text-dust" />
            </div>
          </label>

          {/* Status readout */}
          <div className="flex items-center justify-between gap-3 rounded-lg border border-ash bg-well/50 px-3.5 py-2.5">
            <span className="flex min-w-0 items-center gap-2">
              <span className={`h-1.5 w-1.5 shrink-0 rounded-full ${toneClass} ${busy ? "animate-statusBreathe" : ""}`} />
              <span className="truncate font-header text-xs text-text/90">{phase}</span>
            </span>
            {chipName && <span className="shrink-0 font-header text-[11px] text-dust">{chipName}</span>}
          </div>

          {(busy || complete) && (
            <div>
              <div className="mb-1.5 flex items-center justify-between font-header text-[11px] text-dust">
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
              <div className="mb-1 flex items-center gap-2 font-display text-[10px] uppercase tracking-[0.16em] text-dust">
                <CpuChipIcon className="h-3.5 w-3.5" />
                {t('update.enterBootMode')}
              </div>
              <p className="text-xs leading-relaxed text-dust">{t('update.pairingInstructions')}</p>
            </div>
          )}

          {shownError && (
            <div className="flex items-start gap-2.5 rounded-lg border border-secondary/50 bg-secondary/10 px-3.5 py-3 text-secondary">
              <ExclamationTriangleIcon className="mt-px h-4 w-4 shrink-0" />
              <div className="min-w-0">
                <div className="text-xs font-semibold">{t('update.errorTitle')}</div>
                <div className="mt-0.5 break-words font-header text-[11px] leading-relaxed text-secondary/90">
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
          <span className="min-w-0 truncate font-header text-[11px] text-dust">
            {selectedBoard ? selectedBoard.label : t('update.noBoardSelected')}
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
