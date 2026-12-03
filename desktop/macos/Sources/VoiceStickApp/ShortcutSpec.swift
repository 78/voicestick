import CoreGraphics
import Foundation

enum ExternalInputTriggerMode: String, CaseIterable, Equatable {
    case tap = "tap"
    case hold = "hold"
    case doubleTap = "double_tap"

    var displayName: String {
        switch self {
        case .tap:
            return "Tap"
        case .hold:
            return "Hold"
        case .doubleTap:
            return "Double Tap"
        }
    }
}

struct ModifierKeyDescriptor: Equatable {
    let keyCode: CGKeyCode
    let genericFlagRawValue: UInt64
    let deviceFlagRawValue: UInt64

    var combinedFlagRawValue: UInt64 {
        genericFlagRawValue | deviceFlagRawValue
    }

    static let leftControl = ModifierKeyDescriptor(
        keyCode: 0x3B,
        genericFlagRawValue: CGEventFlags.maskControl.rawValue,
        deviceFlagRawValue: 0x0000_0001 // NX_DEVICELCTLKEYMASK
    )
    static let rightControl = ModifierKeyDescriptor(
        keyCode: 0x3E,
        genericFlagRawValue: CGEventFlags.maskControl.rawValue,
        deviceFlagRawValue: 0x0000_2000 // NX_DEVICERCTLKEYMASK
    )
    static let leftShift = ModifierKeyDescriptor(
        keyCode: 0x38,
        genericFlagRawValue: CGEventFlags.maskShift.rawValue,
        deviceFlagRawValue: 0x0000_0002 // NX_DEVICELSHIFTKEYMASK
    )
    static let rightShift = ModifierKeyDescriptor(
        keyCode: 0x3C,
        genericFlagRawValue: CGEventFlags.maskShift.rawValue,
        deviceFlagRawValue: 0x0000_0004 // NX_DEVICERSHIFTKEYMASK
    )
    static let leftCommand = ModifierKeyDescriptor(
        keyCode: 0x37,
        genericFlagRawValue: CGEventFlags.maskCommand.rawValue,
        deviceFlagRawValue: 0x0000_0008 // NX_DEVICELCMDKEYMASK
    )
    static let rightCommand = ModifierKeyDescriptor(
        keyCode: 0x36,
        genericFlagRawValue: CGEventFlags.maskCommand.rawValue,
        deviceFlagRawValue: 0x0000_0010 // NX_DEVICERCMDKEYMASK
    )
    static let leftOption = ModifierKeyDescriptor(
        keyCode: 0x3A,
        genericFlagRawValue: CGEventFlags.maskAlternate.rawValue,
        deviceFlagRawValue: 0x0000_0020 // NX_DEVICELALTKEYMASK
    )
    static let rightOption = ModifierKeyDescriptor(
        keyCode: 0x3D,
        genericFlagRawValue: CGEventFlags.maskAlternate.rawValue,
        deviceFlagRawValue: 0x0000_0040 // NX_DEVICERALTKEYMASK
    )
    static let fn = ModifierKeyDescriptor(
        keyCode: 0x3F,
        genericFlagRawValue: CGEventFlags.maskSecondaryFn.rawValue,
        deviceFlagRawValue: 0
    )
    static let capsLock = ModifierKeyDescriptor(
        keyCode: 0x39,
        genericFlagRawValue: CGEventFlags.maskAlphaShift.rawValue,
        deviceFlagRawValue: 0
    )
}

struct ShortcutSpec: Equatable {
    enum Kind: Equatable {
        case standaloneModifier(ModifierKeyDescriptor)
        case key(keyCode: CGKeyCode, modifiers: [ModifierKeyDescriptor])
    }

    let rawValue: String
    let kind: Kind

    static func parse(_ raw: String) -> ShortcutSpec? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let lowered = trimmed.lowercased()
        if lowered == "none" || lowered == "off" || lowered == "disabled" {
            return nil
        }

        let tokens = trimmed
            .split(separator: "+")
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() }
            .filter { !$0.isEmpty }
        guard !tokens.isEmpty else { return nil }

        if tokens.count == 1, let modifier = parseModifier(tokens[0]) {
            return ShortcutSpec(rawValue: trimmed, kind: .standaloneModifier(modifier))
        }

        var modifiers: [ModifierKeyDescriptor] = []
        var mainKeyCode: CGKeyCode?

        for (index, token) in tokens.enumerated() {
            let isLast = index == tokens.count - 1
            if !isLast {
                guard let modifier = parseModifier(token) else { return nil }
                if !modifiers.contains(modifier) {
                    modifiers.append(modifier)
                }
            } else {
                if let keyCode = parseRegularKeyCode(token) {
                    mainKeyCode = keyCode
                } else {
                    return nil
                }
            }
        }

        guard let keyCode = mainKeyCode else { return nil }
        return ShortcutSpec(rawValue: trimmed, kind: .key(keyCode: keyCode, modifiers: modifiers))
    }

    private static func parseModifier(_ token: String) -> ModifierKeyDescriptor? {
        switch token {
        case "right_option", "right_opt", "right_alt", "roption", "ropt", "ralt", "option_r", "alt_r":
            return .rightOption
        case "left_option", "left_opt", "left_alt", "loption", "lopt", "lalt", "option_l", "alt_l", "option", "opt", "alt":
            return .leftOption
        case "right_command", "right_cmd", "rcommand", "rcmd", "command_r", "cmd_r":
            return .rightCommand
        case "left_command", "left_cmd", "lcommand", "lcmd", "command_l", "cmd_l", "command", "cmd", "meta", "super":
            return .leftCommand
        case "right_shift", "rshift", "shift_r":
            return .rightShift
        case "left_shift", "lshift", "shift_l", "shift":
            return .leftShift
        case "right_control", "right_ctrl", "rcontrol", "rctrl", "control_r", "ctrl_r":
            return .rightControl
        case "left_control", "left_ctrl", "lcontrol", "lctrl", "control_l", "ctrl_l", "control", "ctrl":
            return .leftControl
        case "fn", "function", "globe":
            return .fn
        case "caps_lock", "capslock", "caps":
            return .capsLock
        default:
            return nil
        }
    }

    private static func parseRegularKeyCode(_ token: String) -> CGKeyCode? {
        if token.hasPrefix("keycode:") {
            let numberPart = String(token.dropFirst("keycode:".count))
            return parseNumericKeyCode(numberPart)
        }
        if token.hasPrefix("0x") {
            return parseNumericKeyCode(token)
        }
        return regularKeyMap[token]
    }

    private static func parseNumericKeyCode(_ text: String) -> CGKeyCode? {
        let value: UInt16?
        if text.hasPrefix("0x") {
            value = UInt16(text.dropFirst(2), radix: 16)
        } else {
            value = UInt16(text, radix: 10)
        }
        guard let value, value <= 0x7F else { return nil }
        return CGKeyCode(value)
    }

    private static let regularKeyMap: [String: CGKeyCode] = [
        // Letters (ANSI)
        "a": 0x00, "s": 0x01, "d": 0x02, "f": 0x03, "h": 0x04, "g": 0x05,
        "z": 0x06, "x": 0x07, "c": 0x08, "v": 0x09, "b": 0x0B, "q": 0x0C,
        "w": 0x0D, "e": 0x0E, "r": 0x0F, "y": 0x10, "t": 0x11, "o": 0x1F,
        "u": 0x20, "i": 0x22, "p": 0x23, "l": 0x25, "j": 0x26, "k": 0x28,
        "n": 0x2D, "m": 0x2E,

        // Digits (ANSI)
        "0": 0x1D, "1": 0x12, "2": 0x13, "3": 0x14, "4": 0x15,
        "5": 0x17, "6": 0x16, "7": 0x1A, "8": 0x1C, "9": 0x19,

        // Punctuation (ANSI)
        "equal": 0x18, "=": 0x18,
        "minus": 0x1B, "-": 0x1B,
        "right_bracket": 0x1E, "]": 0x1E,
        "left_bracket": 0x21, "[": 0x21,
        "quote": 0x27, "'": 0x27,
        "semicolon": 0x29, ";": 0x29,
        "backslash": 0x2A, "\\": 0x2A,
        "comma": 0x2B, ",": 0x2B,
        "slash": 0x2C, "/": 0x2C,
        "period": 0x2F, ".": 0x2F,
        "grave": 0x32, "`": 0x32,

        // Special keys
        "return": 0x24, "enter": 0x24, "kp_enter": 0x4C,
        "tab": 0x30,
        "space": 0x31, "spacebar": 0x31,
        "delete": 0x33, "backspace": 0x33,
        "escape": 0x35, "esc": 0x35,
        "forward_delete": 0x75, "del": 0x75,

        // Arrows
        "left": 0x7B, "left_arrow": 0x7B,
        "right": 0x7C, "right_arrow": 0x7C,
        "down": 0x7D, "down_arrow": 0x7D,
        "up": 0x7E, "up_arrow": 0x7E,

        // Function keys
        "f1": 0x7A, "f2": 0x78, "f3": 0x63, "f4": 0x76, "f5": 0x60,
        "f6": 0x61, "f7": 0x62, "f8": 0x64, "f9": 0x65, "f10": 0x6D,
        "f11": 0x67, "f12": 0x6F, "f13": 0x69, "f14": 0x6B, "f15": 0x71,
        "f16": 0x6A, "f17": 0x40, "f18": 0x4F, "f19": 0x50, "f20": 0x5A
    ]
}
