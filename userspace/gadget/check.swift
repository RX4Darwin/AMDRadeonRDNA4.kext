// check.swift: build.sh runs this before it builds the app: version order, and FSR 4's edit of a Wine prefix's registry.
import Foundation

assert(Driver.older("0.4.0", than: "0.5.0") && !Driver.older("0.5.0", than: "0.4.0") && !Driver.older("0.5.0", than: "0.5.0-test1"))

let reg = "WINE REGISTRY Version 2\n\n[Control Panel] 1\n\"A\"=\"1\"\n\n[Environment] 1796761038\n#time=1dd\n\"TEMP\"=\"C:\\\\t\"\n\n[Keyboard] 2\n\"B\"=\"2\"\n"
let set = Fsr4.setEnvironment(reg, "FSR4_UPGRADE", "1")
assert(Fsr4.environmentValue(set, "FSR4_UPGRADE") == "1" && Fsr4.environmentValue(set, "TEMP") == "C:\\\\t")
assert(set.contains("\"TEMP\"=\"C:\\\\t\"\n\"FSR4_UPGRADE\"=\"1\"\n\n[Keyboard] 2"))      // inside the key, before its blank line
assert(Fsr4.setEnvironment(set, "FSR4_UPGRADE", "1") == set)                               // set twice: once
assert(Fsr4.setEnvironment(set, "FSR4_UPGRADE", nil) == reg)                               // taken out: as it was
assert(Fsr4.environmentValue(reg, "B") == nil)                                             // only HKCU\Environment counts
let noKey = Fsr4.setEnvironment("WINE REGISTRY Version 2\n\n[Keyboard] 2\n\"B\"=\"2\"\n", "FSR4_UPGRADE", "1")
assert(Fsr4.environmentValue(noKey, "FSR4_UPGRADE") == "1" && noKey.hasSuffix("\"FSR4_UPGRADE\"=\"1\"\n"))
print("gadget checks passed")
