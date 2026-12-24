import { useState, useEffect } from 'react';
import { useTranslation } from 'react-i18next';
import { Button, Typography, Input } from "@material-tailwind/react";
// This installed @material-tailwind/react version's Input/Button types don't include
// `label`/`loading` props (present in some other version's docs/examples). Both are
// pre-existing usages preserved as-is with `@ts-expect-error` rather than guessing a
// redesign of the loading/label UX — see TYPESCRIPT_MIGRATION.md's material-tailwind note.
import { ShieldCheckIcon } from '@heroicons/react/24/outline';
import {
    MIN_PASSWORD_LENGTH,
    PasswordTooShortError,
    unlockWithPassword,
    unlockPasswordless,
    IncorrectPasswordError,
} from '../../services/localSecurity/EncryptedStorage';
import { authStateManager, AuthState } from '../../services/localSecurity/AuthStateManager';
import { getErrorMessage } from '../../lib/utils';

interface AuthenticationOverlayProps {
    onAuthSuccess: () => void;
    onClose: () => void;
}

const AuthenticationOverlay = ({ onAuthSuccess, onClose }: AuthenticationOverlayProps) => {
    const { t } = useTranslation();
    const [password, setPassword] = useState('');
    const [error, setError] = useState<string | null>(null);
    const [isLoading, setIsLoading] = useState(false);
    const [authState, setAuthState] = useState<AuthState | null>(null);
    const [showForgotPasswordConfirm, setShowForgotPasswordConfirm] = useState(false);

    // Subscribe to auth state changes and get current state
    useEffect(() => {
        // Set initial state from manager (it may have already initialized)
        const currentState = authStateManager.getState();
        setAuthState(currentState);
        console.log("[AuthenticationOverlay] Initial auth state:", currentState);

        // Subscribe to future changes
        const unsubscribe = authStateManager.subscribe((newState) => {
            console.log("[AuthenticationOverlay] Auth state changed to:", newState);
            setAuthState(newState);
        });

        return unsubscribe;
    }, []);

    const handlePasswordUnlock = async () => {
        if (!password.trim()) {
            setError(t('auth.errorPasswordRequired'));
            return;
        }

        try {
            setError(null);
            setIsLoading(true);
            console.log("[AuthenticationOverlay] Attempting password unlock...");

            await unlockWithPassword(password);
            console.log("[AuthenticationOverlay] Password unlock successful");
            
            // Update state
            authStateManager.setState(AuthState.UNLOCKED);
            setPassword('');
            onAuthSuccess();
        } catch (e: unknown) {
            console.error("[AuthenticationOverlay] Password unlock error:", e);
            setError(
                e instanceof IncorrectPasswordError
                    ? t('auth.errorWrongPassword')
                    : e instanceof PasswordTooShortError
                        ? t('auth.errorPasswordTooShort', { min: MIN_PASSWORD_LENGTH })
                        : t('auth.errorUnlock')
            );
            setIsLoading(false);
        }
    };

    const handlePasswordlessUnlock = async () => {
        try {
            setError(null);
            setIsLoading(true);
            console.log("[AuthenticationOverlay] Attempting passwordless unlock...");

            await unlockPasswordless();
            console.log("[AuthenticationOverlay] Passwordless unlock successful");
            
            // Update state
            authStateManager.setState(AuthState.UNLOCKED);
            onAuthSuccess();
        } catch (e: unknown) {
            console.error("[AuthenticationOverlay] Passwordless unlock error:", e);
            setError(t('auth.errorUnlock'));
            setIsLoading(false);
        }
    };

    const handleSetPasswordFirstTime = async () => {
        if (!password.trim()) {
            setError(t('auth.errorPasswordRequired'));
            return;
        }

        try {
            setError(null);
            setIsLoading(true);
            console.log("[AuthenticationOverlay] Setting password for first time...");

            await unlockWithPassword(password);
            console.log("[AuthenticationOverlay] First-time password setup successful");
            
            // Update state
            authStateManager.setState(AuthState.UNLOCKED);
            setPassword('');
            onAuthSuccess();
        } catch (e: unknown) {
            console.error("[AuthenticationOverlay] First-time setup error:", e);
            setError(
                e instanceof PasswordTooShortError
                    ? t('auth.errorPasswordTooShort', { min: MIN_PASSWORD_LENGTH })
                    : t('auth.errorSetup')
            );
            setIsLoading(false);
        }
    };

    const handleRecoverFromCorruption = async () => {
        try {
            setError(null);
            setIsLoading(true);
            console.log("[AuthenticationOverlay] Recovering from corruption...");

            await authStateManager.attemptRecoveryFromCorruption();
            setPassword('');
            setIsLoading(false);
        } catch (e: unknown) {
            console.error("[AuthenticationOverlay] Recovery error:", e);
            setError(t('auth.errorRecovery', { message: getErrorMessage(e) }));
            setIsLoading(false);
        }
    };

    const handleForgotPassword = async () => {
        try {
            setError(null);
            setIsLoading(true);
            console.log("[AuthenticationOverlay] Resetting all data...");

            await authStateManager.attemptRecoveryFromCorruption();
            setPassword('');
            setIsLoading(false);
        } catch (e: unknown) {
            console.error("[AuthenticationOverlay] Reset error:", e);
            setError(t('auth.errorReset', { message: getErrorMessage(e) }));
            setIsLoading(false);
        }
    };

    // Don't render until state is determined
    if (authState === null || authState === AuthState.LOADING) {
        return null;
    }

    // Don't render if already unlocked
    if (authState === AuthState.UNLOCKED) {
        return null;
    }

    return (
        <div className="fixed inset-0 bg-background/80 backdrop-blur-sm flex flex-col justify-center items-center z-[9999] p-4" onClick={onClose}>
            <div className="border border-ash bg-ink p-5 md:p-6 rounded-xl w-11/12 max-w-lg flex flex-col justify-center items-center shadow-panel relative" onClick={(e) => e.stopPropagation()}>
                {/* Close Button - only show if not corrupted */}
                {authState !== AuthState.CORRUPTED && (
                    <button
                        onClick={onClose}
                        className="absolute top-2.5 right-2.5 bg-transparent border-0 text-2xl cursor-pointer text-text"
                    >
                        ×
                    </button>
                )}

                {/* FIRST TIME SETUP */}
                {authState === AuthState.FIRST_TIME && (
                    <>
                        <Typography type="h4" className="text-text font-header normal-case font-semibold text-center mb-4">
                            {t('auth.welcome')}
                        </Typography>

                        <Typography type="h6" className="text-text text-sm text-center mb-6">
                            {t('auth.chooseSecurity')}
                        </Typography>

                        <Typography type="h6" className="text-text text-xs text-center mb-3">
                            {t('auth.setPasswordPrompt')}
                        </Typography>

                        <Input
                            type="password"
                            // @ts-expect-error
                            label={t('auth.createPassword')}
                            value={password}
                            onChange={(e) => setPassword(e.target.value)}
                            onKeyDown={(e) => e.key === 'Enter' && handleSetPasswordFirstTime()}
                            disabled={isLoading}
                            className="mb-2 text-text"
                        />
                        <Typography type="h6" className="text-dust text-xs text-center mb-4">
                            {t('auth.passwordMinHint', { min: MIN_PASSWORD_LENGTH })}
                        </Typography>

                        <Button
                            onClick={handleSetPasswordFirstTime}
                            // @ts-expect-error
                            loading={isLoading.toString()}
                            disabled={isLoading || !password.trim()}
                            className='w-full min-h-10 mb-3 bg-primary text-white hover:bg-primary/85 active:bg-primary/75 flex flex-wrap items-center justify-center p-2'
                        >
                            <Typography type="h6" className={`text-white font-sans normal-case font-semibold ${isLoading ? "hidden" : ""}`}>
                                {t('auth.setPasswordAndContinue')}
                            </Typography>
                        </Button>

                        <Typography type="h6" className="text-text text-xs text-center mb-3 border-t border-ash pt-3 mt-3">
                            {t('auth.orWithoutPassword')}
                        </Typography>

                        <Button
                            onClick={handlePasswordlessUnlock}
                            // @ts-expect-error
                            loading={isLoading.toString()}
                            disabled={isLoading}
                            className='w-full min-h-10 flex flex-wrap items-center justify-center bg-orange border-none p-2'
                        >
                            <Typography type="h6" className={`text-text normal-case font-semibold ${isLoading ? "hidden" : ""}`}>
                                {t('auth.usePasswordless')}
                            </Typography>
                        </Button>

                        <Typography type="h6" className="text-dust text-xs font-normal text-center mt-4">
                            {t('auth.passwordlessNote')}
                        </Typography>
                    </>
                )}

                {/* AWAITING PASSWORD */}
                {authState === AuthState.AWAITING_PASSWORD && !showForgotPasswordConfirm && (
                    <>
                        <Typography type="h4" className="text-text font-header normal-case font-semibold text-center mb-4">
                            {t('auth.unlockTitle')}
                        </Typography>

                        <Typography type="h6" className="text-text text-sm font-normal text-center mb-4">
                            {t('auth.enterPassword')}
                        </Typography>

                        <Input
                            type="password"
                            // @ts-expect-error
                            label={t('auth.passwordLabel')}
                            value={password}
                            onChange={(e) => setPassword(e.target.value)}
                            onKeyDown={(e) => e.key === 'Enter' && handlePasswordUnlock()}
                            disabled={isLoading}
                            className="mb-4 text-text"
                        />

                        <Button
                            onClick={handlePasswordUnlock}
                            // @ts-expect-error
                            loading={isLoading.toString()}
                            disabled={isLoading || !password.trim()}
                            className='w-full min-h-10 mb-3 bg-primary text-white hover:bg-primary/85 active:bg-primary/75 flex flex-wrap items-center justify-center p-2'
                        >
                            <Typography type="h6" className={`text-white font-sans normal-case font-semibold ${isLoading ? "hidden" : ""}`}>
                                {t('auth.unlock')}
                            </Typography>
                        </Button>

                        <button
                            onClick={() => {
                                setShowForgotPasswordConfirm(true);
                            }}
                            className="text-sm text-primary hover:text-primary/85 underline mt-2"
                            disabled={isLoading}
                        >
                            {t('auth.forgotPassword')}
                        </button>
                    </>
                )}

                {/* FORGOT PASSWORD CONFIRMATION */}
                {authState === AuthState.AWAITING_PASSWORD && showForgotPasswordConfirm && (
                    <>
                        <Typography type="h5" className="text-text font-header normal-case font-semibold text-center mb-4">
                            {t('auth.resetAllTitle')}
                        </Typography>

                        <Typography className="text-text text-lg font-body text-center mb-6">
                            {t('auth.resetAllBody')}
                        </Typography>

                        <div className="w-full flex gap-3">
                            <Button
                                onClick={() => setShowForgotPasswordConfirm(false)}
                                className='flex-1 min-h-10 bg-ash border-none flex flex-wrap items-center justify-center p-2'
                            >
                                <Typography type="h6" className="text-text font-header font-semibold">
                                    {t('auth.consultOracle')}
                                </Typography>
                            </Button>

                            <Button
                                onClick={async () => {
                                    setShowForgotPasswordConfirm(false);
                                    setPassword('');
                                    setError(null);
                                    await handleForgotPassword();
                                }}
                                // @ts-expect-error
                                loading={isLoading.toString()}
                                disabled={isLoading}
                                className='flex-1 min-h-10 bg-secondary border-none text-white flex flex-wrap items-center justify-center p-2'
                            >
                                <Typography type="h6" className={`text-white font-header font-semibold ${isLoading ? "hidden" : ""}`}>
                                    {t('auth.resetEverything')}
                                </Typography>
                            </Button>
                        </div>
                    </>
                )}

                {/* AWAITING PASSWORDLESS */}
                {authState === AuthState.AWAITING_PASSWORDLESS && (
                    <>
                        <Typography type="h4" className="text-text font-header normal-case font-semibold text-center mb-4">
                            {t('auth.unlockTitle')}
                        </Typography>

                        <Typography type="h6" className="text-text text-sm font-normal text-center mb-6">
                            {t('auth.passwordlessDesc')}
                        </Typography>

                        <Button
                            onClick={handlePasswordlessUnlock}
                            // @ts-expect-error
                            loading={isLoading.toString()}
                            disabled={isLoading}
                            className='w-full min-h-10 flex flex-wrap items-center justify-center bg-primary text-white hover:bg-primary/85 border-none p-2'
                        >
                            <Typography type="h6" className={`text-white normal-case font-semibold ${isLoading ? "hidden" : ""}`}>
                                {t('auth.unlock')}
                            </Typography>
                        </Button>
                    </>
                )}

                {/* CORRUPTED STATE */}
                {authState === AuthState.CORRUPTED && (
                    <>
                        <div className="flex justify-center mb-4">
                            <ShieldCheckIcon className="h-12 w-12 text-orange" />
                        </div>

                        <Typography type="h4" className="text-orange font-header normal-case font-semibold text-center mb-4">
                            {t('auth.corruptedTitle')}
                        </Typography>

                        <Typography type="h6" className="text-text text-sm font-normal text-center mb-6">
                            {t('auth.corruptedBody')}
                        </Typography>

                        <Typography type="h6" className="text-dust text-xs text-center mb-6 italic">
                            <span className="text-orange">{t('auth.noteLabel')}</span> {t('auth.corruptedNote')}
                        </Typography>

                        <Button
                            onClick={handleRecoverFromCorruption}
                            // @ts-expect-error
                            loading={isLoading.toString()}
                            disabled={isLoading}
                            className='w-full min-h-10 bg-primary text-white hover:bg-primary/85 active:bg-primary/75 flex flex-wrap items-center justify-center p-2'
                        >
                            <Typography type="h6" className={`text-white normal-case font-semibold ${isLoading ? "hidden" : ""}`}>
                                {t('auth.resetFresh')}
                            </Typography>
                        </Button>
                    </>
                )}

                {/* ERROR MESSAGE */}
                {error && (
                    <div className="mt-4 p-3 bg-ash/40 border border-secondary/60 rounded-md text-secondary w-full text-center">
                        <Typography type="h6" className="text-sm">
                            {error}
                        </Typography>
                    </div>
                )}
            </div>
        </div>
    );
};

export default AuthenticationOverlay;
