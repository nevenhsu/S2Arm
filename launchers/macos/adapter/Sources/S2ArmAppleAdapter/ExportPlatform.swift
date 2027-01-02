import Foundation

/// 出包平台：iPhone / iPad（同一个 iOS 包）、Apple TV、Mac，按这个顺序列。
public enum ExportPlatform: String, CaseIterable, Identifiable {
    case ios, tvos, mac

    public var id: String { rawValue }

    /// 这份 App 带了哪些平台的引擎。打包时可以只带一部分（例如只做 Mac 版），没带的平台界面上不列、也勾不上。
    nonisolated(unsafe) public static var included: Set<ExportPlatform> = Set(allCases)

    /// 这份 App 能出这个平台。
    public var released: Bool { Self.included.contains(self) }

    /// 出这个平台交哪种 build。
    public var target: EngineTarget {
        switch self {
        case .ios: return .iPhone
        case .tvos: return .appleTV
        case .mac: return .mac
        }
    }

    /// 记住的勾选（平台 id 列表）里玩家能出的，按页面顺序；没带的平台永远不算。
    /// 一个平台一个作业，就按这个顺序排队。
    public static func picked(_ stored: [String]) -> [ExportPlatform] {
        allCases.filter { $0.released && stored.contains($0.rawValue) }
    }

    /// 勾上 / 取消一个平台后的列表（没带的不动）。
    public static func toggled(_ stored: [String], _ platform: ExportPlatform) -> [String] {
        guard platform.released else { return stored }
        return stored.contains(platform.rawValue) ? stored.filter { $0 != platform.rawValue } : stored + [platform.rawValue]
    }
}
