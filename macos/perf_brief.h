// 画面右上角的数字（Mac，#2207 起；2027-01-01 改版）：帧率自己一颗胶囊，下面一块固定宽度、一项一行（内存、编译进度），都是毛玻璃。
//   三项各有开关，在「显示」面板（macos/display_panel.m）里改；⌃⌘P 切换帧率。画面在 InGameUI 的 InGameHud。主线程调。
#import <AppKit/AppKit.h>

typedef NS_OPTIONS(NSUInteger, S2APerfItems) { S2APerfFPS = 1, S2APerfMemory = 2, S2APerfCompile = 4 };
S2APerfItems s2a_perf_items(void);                      // 玩家开着哪几项（偏好，跨局记住；帧率同 iPhone 齿轮「性能浮层」一个键）
void s2a_perf_set(S2APerfItems item, BOOL on);          // 记下一项的开关（不重画，之后调 apply）
// 在 view 右上角显示 / 去掉；重复调用只更新、不叠加
void s2a_perf_brief_apply(NSView *view, S2APerfItems items);
// 立即刷新一次（定时器每 0.5 秒也会刷新）；没有浮层返回 nil，否则返回这一次画的内容 {fps?, rows: [[名称, 值]]}
NSDictionary *s2a_perf_brief_refresh(void);
// 编译进度给「显示」面板：{title, detail}；这款没有清单返回 nil
NSDictionary *s2a_perf_compile_info(void);
