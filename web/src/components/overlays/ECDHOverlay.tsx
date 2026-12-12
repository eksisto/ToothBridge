import { useState, useContext, useRef, useEffect } from 'react';
import type { KeyboardEvent, MouseEvent } from 'react';
import { useTranslation } from 'react-i18next';
import { ECDHContext } from '../../context/ECDHContext';
import { Button, Typography, Spinner } from "@material-tailwind/react";
import { KeyIcon, ExclamationTriangleIcon } from '@heroicons/react/24/outline';
import { BLEContext, ConnectionStatus, isFailureStatus } from '../../context/BLEContext';
import { FailureNotice } from '../shared/FailureNotice';
import { getErrorMessage } from '../../lib/utils';
import { V2_PROTOCOL, PairingCodeMismatchError } from '../../services/packetService/v2';

interface ECDHOverlayProps {
    onChangeOverlay: (overlay: string | null) => void;
}

const ECDHOverlay = ({ onChangeOverlay }: ECDHOverlayProps) => {
    const { t } = useTranslation();
    const { processPeerKeyAndGenerateSharedSecret, clearPqcIdentity } = useContext(ECDHContext)!;
    const [keyInput, setkeyInput] = useState("");
    const [error, setError] = useState<string | null>(null);
    const [capsLockEnabled, setCapsLockEnabled] = useState(false);
    const { device, pktCharacteristic, status, failure, sendUnencrypted, forgetKnownCaps, pairPqcDevice } = useContext(BLEContext)!;
    const keyRef = useRef<HTMLInputElement | null>(null);
    // Set once this overlay has sent an AUTH packet; distinguishes a fresh
    // PEER_UNKNOWN reply (device not in pairing mode) from the initial
    // "not paired yet" state the overlay opens in
    const [authSent, setAuthSent] = useState(false);
    const deviceRejected = authSent
        && (status === ConnectionStatus.connected || status === ConnectionStatus.legacyPairing);

    const [isLoading, setisLoading] = useState(false);
    // Enter can fire twice before React re-renders the disabled button; the ref
    // is set synchronously so the second submit is a no-op.
    const busyRef = useRef(false);

    function sleep(ms: number): Promise<void> {
        return new Promise(resolve => setTimeout(resolve, ms));
    }

    // Handle capslock detection
    const handleKeyDown = (event: KeyboardEvent<HTMLInputElement>) => {
        handleSubmit(event);
    };

    const handleKeyUp = (event: KeyboardEvent<HTMLInputElement>) => {
        // Check capslock on key up to detect toggle
        setCapsLockEnabled(event.getModifierState("CapsLock"));
    };

    const handleClick = (event: MouseEvent<HTMLInputElement>) => {
        // Check capslock on click
        setCapsLockEnabled(event.getModifierState("CapsLock"));
    };

    // Handle submit when user (or ToothBridge) presses Enter in the input field
    const handleSubmit = (event: KeyboardEvent<HTMLInputElement>) => {
        if (busyRef.current || keyInput.trim() === "")
            return;

        if (event.key === 'Enter'){
            computeSecret();
        }
    }

    // Use the context function to handle entire key exchange.
    // Suite-2 firmware exposes an ML-DSA identity package and the typed value
    // is its SHA-256 commitment; pre-batch-5 firmware falls back to the old
    // P-256 public-key paste.
    const computeSecret = async () => {
        if (busyRef.current) return;
        busyRef.current = true;
        try {
            setError(null);
            setisLoading(true);

            const usedPqc = await pairPqcDevice(keyInput.trim());
            if (!usedPqc) {
                // Pre-batch-5 firmware: drop any stale suite-2 identity so the
                // next connect does not keep preferring suite 2.
                await clearPqcIdentity(device!.macAddress!);
                const b64SelfPublic = await processPeerKeyAndGenerateSharedSecret(
                    keyInput.trim(),
                    device!.macAddress!
                );

                await sleep(2000); // Wait for 2 seconds after generating the shared secret
                // Re-pairing is the explicit way out of a capability pin, then ask
                // for the v2 hybrid handshake (old firmware ignores the field).
                forgetKnownCaps(device!.macAddress!);
                await sendUnencrypted(b64SelfPublic, V2_PROTOCOL.suite);
            }
            setAuthSent(true);

        } catch (e: unknown) {
            // A wrong commitment gets the localized "long-press and try again"
            // guidance, not an English Error string inside a zh-CN dialog.
            setError(e instanceof PairingCodeMismatchError
                ? t('ecdh.mismatch')
                : t('ecdh.error', { message: getErrorMessage(e) }));
        } finally {
            busyRef.current = false;
            setisLoading(false);
        }
    };

    // A key mismatch (wrong pasted key) is reported by the connection layer;
    // surface it inside the pairing dialog so the user can re-paste right here.
    // A handshake that never completed is a different failure (interrupted
    // link or unusable stored pairing), so keep the two messages apart.
    useEffect(() => {
        if (status === ConnectionStatus.mismatch || status === ConnectionStatus.handshakeFailed) {
            setisLoading(false);
        }
    }, [status]);

    // The dialog covers the navbar, so it repeats the failure the banner shows:
    // category copy plus the branch id, so a screenshot is enough to locate the
    // failing call site. Pairing-code mismatches stay in `error` above, because
    // they never fail the link.
    const failureStatus = isFailureStatus(status) && failure !== null;

    // A rejected pairing and a failed link can be true at once (the dialog was
    // opened from a failure banner). Show one alert: the failure explains more.
    const showDeviceRejected = deviceRejected && !failureStatus;

    // Focus the input field when the overlay is shown
    useEffect(() => {
        keyRef.current?.focus();
    }, []);

    // Close overlay if device disconnects
    useEffect(() => {
        if (!device) {
            onChangeOverlay(null);
        }
    }, [device, onChangeOverlay]);

    return (
        <div className="fixed inset-0 bg-background/80 backdrop-blur-sm flex flex-col justify-center items-center z-[9999] p-4" onClick={() => onChangeOverlay(null)}>
            <div className="border border-ash bg-ink p-5 md:p-6 rounded-xl w-11/12 max-w-lg flex flex-col justify-center items-center shadow-panel relative" onClick={(e) => e.stopPropagation()}>
                {/* Close Button*/}
                <button
                    onClick={() => onChangeOverlay(null)}
                    className="absolute top-2.5 right-2.5 bg-transparent border-0 text-2xl cursor-pointer text-text"
                >
                ×
                </button>

                <Typography variant="h4" className="text-text font-header normal-case font-semibold">
                    <span className="text-dust">{t('ecdh.title', { name: device?.name ?? "" })}</span>
                </Typography>

                <input
                    ref={keyRef}
                    type="password"
                    placeholder={t('ecdh.pairingKeyPlaceholder')}
                    value={keyInput}
                    onChange={(e) => setkeyInput(e.target.value)}
                    onClick={handleClick}
                    onKeyDown={handleKeyDown}
                    onKeyUp={handleKeyUp}
                    className='w-full h-10 opacity-1 text-text bg-ink border border-3 border-ash rounded-md p-2 my-4 font-body
                    focus:outline-none focus:border-primary focus:ring-primary-ash'
                />

                <Typography variant="small" className="text-dust text-xs text-center -mt-2 mb-2">
                    {t('ecdh.keyHint')}
                </Typography>

                {failureStatus && failure && (
                    <div className="w-full bg-secondary/20 border border-secondary rounded-md p-3 mb-2 flex items-start gap-2" role="alert">
                        <ExclamationTriangleIcon className="h-6 w-6 text-secondary shrink-0" />
                        <div className="min-w-0">
                            <FailureNotice
                                failure={failure}
                                messageClassName="text-secondary font-medium"
                            />
                        </div>
                    </div>
                )}

                {showDeviceRejected && (
                    <div className="w-full bg-orange/20 border border-orange rounded-md p-3 mb-2 flex items-start gap-2" role="alert">
                        <ExclamationTriangleIcon className="h-6 w-6 text-orange shrink-0" />
                        <Typography variant="h6" className="text-orange text-sm normal-case font-medium text-left">
                            {t('ecdh.rejected')}
                        </Typography>
                    </div>
                )}

                {capsLockEnabled && (
                    <div className="w-full bg-orange/20 border border-orange rounded-md p-3 mb-2 flex items-center gap-2">
                        <ExclamationTriangleIcon className="h-6 w-6 text-orange" />
                        <Typography variant="h6" className="text-orange text-sm">
                            {t('ecdh.capsLock')}
                        </Typography>
                    </div>
                )}

                {/* This @material-tailwind/react version's Button type has no `loading` prop
                    (present in some other version's docs) — pre-existing usage kept as-is. */}
                <Button
                    onClick={computeSecret}
                    // @ts-expect-error
                    loading={isLoading.toString()}
                    disabled={keyInput.trim().length < 44 || !pktCharacteristic || isLoading}
                    className='w-full h-10 my-4 bg-primary text-text hover:bg-primary-ash focus:bg-primary-focus active:bg-primary-active
                     border-none flex items-center justify-center size-sm'>

                    <KeyIcon className={`h-7 w-7 mr-2  ${isLoading? "hidden":""}`} />
                    <Spinner className={`h-7 w-7 mr-2  ${isLoading? "":"hidden"}`} />

                    {/* Paste to Device */}
                    <Typography variant="h6" className={`font-header text-text normal-case font-semibold ${isLoading? "hidden":""}`}>{t('ecdh.pairButton')}</Typography>
                </Button>


                <Typography variant="h6" className={`text-text text-sm text-center my-2`}>
                        {t('ecdh.howToTitle')}
                </Typography>

                <div className="bg-ash rounded-lg p-4 my-2 gap-2 flex flex-col justify-center items-center">


                    <Typography variant="h6" className={`text-text text-md text-center mb-2`}>
                        {t('ecdh.step1')}
                    </Typography>

                    <Typography variant="h6" className={`text-text text-md text-center`}>
                        {t('ecdh.step2')}
                    </Typography>

                </div>

                <Typography variant="h6" className={`text-primary text-sm text-center mt-2`}>
                    {t('ecdh.step3')}
                </Typography>

                {error && (
                    <div className="mt-5 text-secondary">
                        {error}
                    </div>
                )}
            </div>
        </div>
    );
};

export default ECDHOverlay;

