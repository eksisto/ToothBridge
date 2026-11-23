import HeroSection from './sections/HeroSection';
import WhySection from './sections/WhySection';
import LineageSection from './sections/LineageSection';

// A normal scrolling page: the old slide-wheel trapped scrolling inside three
// crossfading screens, which hid content and fought the desktop app's expected
// scroll behavior. Sections stack in flow instead and manage their own width —
// the interactive demo runs wider than the text sections.
export default function About() {
    return (
        <div className="relative flex-1 w-full bg-transparent text-text overflow-y-auto z-10">
            <div className="w-full px-4 sm:px-6 xl:px-12 pb-16">
                <HeroSection />
                <WhySection />
                <LineageSection />
            </div>
        </div>
    );
}
