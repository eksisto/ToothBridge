// Desktop-only device picker: when the native scan finds several ToothBridge
// devices the user picks one here (the web host uses the browser's own picker,
// so this overlay never shows there).

import { useTranslation } from "react-i18next";
import { useBLEContext } from "../../context/BLEContext";
import { Button, Typography } from "@material-tailwind/react";
import { SignalIcon } from "@heroicons/react/24/outline";

export default function DevicePickerOverlay() {
    const { t } = useTranslation();
    const { scanChoices, selectDevice, cancelDeviceSelection } = useBLEContext()!;
    if (!scanChoices) return null;

    return (
        <div className="fixed inset-0 bg-background/80 backdrop-blur-sm flex flex-col justify-center items-center z-[9999] p-4" onClick={cancelDeviceSelection}>
            <div className="border border-ash bg-ink p-5 rounded-xl w-11/12 max-w-md flex flex-col gap-3 shadow-panel" onClick={(e) => e.stopPropagation()}>
                <div className="flex items-center gap-2">
                    <SignalIcon className="h-5 w-5" />
                    <Typography variant="h5" className="font-normal text-text">{t('devicePicker.title')}</Typography>
                </div>
                <div className="flex flex-col gap-2">
                    {scanChoices.map((d) => (
                        <button
                            key={d.id}
                            onClick={() => selectDevice(d.id)}
                            className="text-left px-4 py-3 rounded-md border border-secondary/40 hover:border-primary transition-colors cursor-pointer"
                        >
                            <Typography variant="paragraph" className="text-text">{d.name ?? t('devicePicker.defaultName')}</Typography>
                            {d.mac && <Typography variant="small" className="opacity-60">{d.mac}</Typography>}
                        </button>
                    ))}
                </div>
                <button onClick={cancelDeviceSelection} className="self-end text-sm text-text/70 hover:text-text cursor-pointer">{t('devicePicker.cancel')}</button>
            </div>
        </div>
    );
}
