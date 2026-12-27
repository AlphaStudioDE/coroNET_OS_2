package de.alphastudio.coronet2.ui

internal val ledCategoryNames = listOf("IDLE", "PRINT", "PAUSE", "ERROR", "FINISH", "OTHER")

// Used only while an older device or an unavailable Wi-Fi link cannot provide /api/led/catalog.
internal val fallbackLedAnimationCatalog = listOf(
    listOf(
        "Rainbow", "Fireplace", "Ocean", "Star Pulse", "Meteor",
        "Twinkle", "Larson", "Lava", "Gradient", "Plasma",
        "Section Breathe", "Snow", "Color Wipe", "Moonlight", "Tetris",
        "Running", "Bubbles", "Drift", "Candle", "Starfield",
        "Aurora Ribbon", "Rainbow Glitter", "Soft Comet", "Kaleidoscope", "Breathing Orbit",
        "Pixel Fireflies", "Cosmic Dust", "Theater Glow", "Tidal Pool", "Neon Drift",
        "Ready Breath", "Ambient Clock", "Temp Idle", "Last Print Echo", "WiFi Beacon",
        "Sleepy Core", "Material Shelf", "Status Ring", "Chamber Lantern", "Ready Split",
        "Calm Tide", "Zen Garden", "Dusk Horizon", "Silk Flow", "Northern Sleep",
        "Dew Sparks", "Lamp Glow", "Cloud Drift", "Quiet Comet", "Section Calm",
    ),
    listOf(
        "Progress Bar", "Laser", "Wave", "Thermal", "Stripes",
        "Progress Pulse", "Comet", "Active Section", "Running", "Breathe",
        "Wipe", "Shimmer", "Bicolor", "Thermometer", "Snake",
        "Rainbow Progress", "Heartbeat", "DNA Helix", "Pixel Rain", "Orbit",
        "Extruder Spark", "Layer Scan", "Heat Ripple", "Filament Comets", "Progress Theater",
        "Nozzle Trace", "Build Plate", "Micro Steps", "Flow Wave", "Toolhead Orbit",
        "Thermal Balance", "Material Core", "Heat Soak", "Stability Monitor", "Layer Engine",
        "Time Tunnel", "Chamber Aura", "Filament Flow", "Process Stack", "Health Beacon",
        "Finish Pressure", "Dual Temp Meter", "Layer Pulse", "Toolpath Echo", "Thermal Ribbon",
        "Infill Grid", "Filament Beads", "Time Flow", "Stepper Ticks", "Calm Build",
        "Quality Guard", "Nozzle Heat", "Layer Fill",
    ),
    listOf(
        "Amber", "Hazard", "Freeze", "Radar", "Heartbeat",
        "Progress Bar", "Crossfade", "Phase", "Yellow-White", "Watchful Eyes",
        "Amber Strobe", "Zigzag", "Neon", "Hourglass", "Amber Wave",
        "Bounce", "Slow Comet", "Spinner", "Morse Wait", "Blue Breathe",
        "Soft Hold", "Amber Theater", "Breathing Dots", "Waiting Ripple", "Parking Lights",
        "Dim Sparks", "Slow Scan", "Frozen Gold", "Clock Tick", "Calm Orbit",
        "Holding Pattern", "Breathing Amber", "Resume Gate", "Temp Keepalive", "Soft Attention",
        "Operator Wait", "Frozen Layer", "Filament Hold", "Do Not Touch", "Heat Hold Split",
        "Calm Down", "Still Water", "Soft Lantern", "Hold Orb", "Suspended Layer",
        "Gentle Reminder", "Breath Gate", "Waiting Room", "Tool Park", "Resume Ramp",
    ),
    listOf(
        "Blink", "SOS", "Alarm", "Critical", "Police",
        "Red Breathe", "Heartbeat", "Strobe", "Red Wave", "Xenon",
        "Siren", "Thunder", "Countdown", "Glitch", "Alarm Chase",
        "Danger Stripe", "Pulse Alert", "Redout", "Emergency", "Meltdown",
        "Crash", "Red Theater", "Fault Ripple", "Hot Zone", "Panic Comets",
        "Lockdown", "Warning Ticks", "Breach Scan", "Fault Sparks", "Red Juggle",
        "Evacuate", "Cause Hint", "Stack Light", "Smart Heartbeat", "Location Split",
        "Blackout Flash", "Recovery Wait", "Siren Scan", "Diagnostic Bits", "Service Beacon",
        "Safe Shutdown", "Calm Alert", "Fault Locator", "Thermal Cut", "Network Lost",
        "Service Code", "Containment", "Safe Breath", "Escalation", "Repair Beacon",
        "Cooling Alarm",
    ),
    listOf(
        "Sweep", "Rainbow", "Pulse", "Filament", "Fireworks",
        "Curtain", "Confetti", "Gold Rain", "Strobe Party", "Bouncing Balls",
        "Rainbow Explosion", "Disco", "Heart", "Color Spiral", "Sparkle",
        "Champagne", "Wipe Out", "Fill", "Waterfall", "Starburst",
        "Victory Lap", "Gold Theater", "Ribbon Dance", "Trophy Glow", "Star Glitter",
        "Dual Comets", "Applause", "Prism Bloom", "Pixel Toast", "Crown Chase",
        "Cooldown Progress", "Print Signature", "Smart Applause", "Take Me", "Cool To Touch",
        "Last Layer Glow", "Gallery Mode", "Filament Fireworks", "Inspection Light", "Quiet Pride",
        "Calm Done", "Silk Unveil", "Golden Hour", "Starfall", "Signature Sweep",
        "Inspect Ready", "Print Echo", "Soft Applause", "Cooldown Aura", "Showcase Loop",
    ),
    listOf(
        "Matrix", "Candle", "Static Rainbow", "Neon Club", "Synthwave",
        "Jellyfish", "Snow", "Sunset", "Volcano", "Techno",
        "Dragon Blood", "Aurora", "Cyberpunk", "Nebula", "Submarine",
        "Pride", "Plasma", "Bouncing Balls", "Cop Car", "Strobe Party",
        "Sunrise", "Ocean Depth", "Radiation", "Pastel", "Electric",
        "Rainbow Pulse", "Carnival", "Neon Sign", "Motion Detect", "Retro TV",
        "Crystal", "Fire and Ice", "Laser Grid", "Galaxy Spin", "Comet Twins",
        "Deep Sea Pulse", "Solar Wind", "Pixel Circus", "Mint Breeze", "Ruby Scan",
        "Arcade Chase", "Stardust", "Ice Cave", "Firework Trail", "Chroma Ring",
        "Ghost Light", "Toxic Wave", "Copper Spark", "Blueprint", "Magma Flow",
        "Candy Stripe", "Quantum Dots", "Showroom Loop", "Audio Reactive", "Weather Mood",
        "Clock Aurora", "Filament Gallery", "Maintenance", "Calibration", "Heatmap Demo",
        "Product Hero", "Night Light", "Focus Mode", "Party Lock", "Retro Terminal",
        "Plasma Core", "Status Mirror", "Time Breath", "Section Demo", "Cinema Idle",
        "Luxury Ambient", "Spectrum Scanner", "Calm Down", "Meditation", "Bioluminescence",
        "Liquid Glass", "Ember Room", "Neon Rain", "Solar Eclipse", "Crystal Prism",
        "Royal Aurora", "Data Stream",
    ),
)

internal val soundScenarioNames = listOf("PRINT START", "PRINT FINISH", "ERROR", "PAUSE", "IDLE")
internal val ledSectionNames = listOf("RIGHT", "CENTER", "LEFT", "INSIDE")
internal val calibrationColorNames = listOf("RED", "ORANGE", "YELLOW", "GREEN", "CYAN", "BLUE", "VIOLET", "MAGENTA")
internal val pandaModeNames = listOf("OFF", "AUTO", "PREHEAT", "TEMPER", "FORCED", "DRY")
internal val pandaDryPresetNames = listOf("PLA", "PETG", "ABS / ASA", "TPU", "NYLON / PA", "PC", "CUSTOM")
