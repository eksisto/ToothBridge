import * as React from 'react';
import { cva } from 'class-variance-authority';
import type { VariantProps } from 'class-variance-authority';
import { cn } from '../../lib/utils';

// One button vocabulary for the whole app. Disabled states are expressed per
// variant instead of by each call site: filled actions keep their shape and
// drop to the muted surface, outline/ghost actions fade. `pointer-events-none`
// keeps hover from firing on disabled controls.
const buttonVariants = cva(
    'inline-flex items-center justify-center gap-2 whitespace-nowrap rounded-md font-body text-sm font-medium transition-colors disabled:pointer-events-none',
    {
        variants: {
            variant: {
                primary: 'bg-primary text-white hover:bg-primary/85 disabled:bg-ash disabled:text-dust',
                secondary: 'border border-ash text-text hover:bg-ash/60 disabled:opacity-40 data-[fake-hover=true]:bg-ash/60',
                danger: 'bg-secondary text-white hover:bg-secondary/85 disabled:bg-ash disabled:text-dust',
                ghost: 'text-dust hover:text-text hover:bg-ash/60 disabled:opacity-40 data-[fake-hover=true]:bg-ash/60 data-[fake-hover=true]:text-text',
            },
            // Touch devices get 44px targets; the desktop layout keeps its
            // compact heights from lg up.
            size: {
                sm: 'h-11 px-3 text-xs lg:h-8',
                md: 'h-11 px-4 text-sm lg:h-9',
                lg: 'h-12 px-5 text-sm lg:h-10',
                icon: 'h-11 w-11 p-0 lg:h-8 lg:w-8',
            },
        },
        defaultVariants: {
            variant: 'primary',
            size: 'md',
        },
    }
);

export interface ButtonProps
    extends React.ComponentProps<'button'>,
        VariantProps<typeof buttonVariants> {}

export const Button = React.forwardRef<HTMLButtonElement, ButtonProps>(
    ({ className, variant, size, ...props }, ref) => {
        return (
            <button
                ref={ref}
                data-slot="button"
                className={cn(buttonVariants({ variant, size, className }))}
                {...props}
            />
        );
    }
);
Button.displayName = 'Button';
