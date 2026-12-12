//! 仅将临时仓库交给 Git 门面；不切换开发项目的 HEAD 或改用户配置。
use super::*;
use cpui::{Key, Offscreen, accesskit::Role};
use std::{process::Command, sync::mpsc};

/// 等真实 Hub 唤醒，保留工作台正常的代号过滤和操作完成处理。
fn wait(app: &mut Workbench, wake: &mpsc::Receiver<()>, done: impl Fn(&Workbench) -> bool) {
    let deadline = Instant::now() + Duration::from_secs(15);
    loop {
        for event in app.service().events.drain() {
            app.event(event);
        }
        if done(app) {
            return;
        }
        wake.recv_timeout(deadline.saturating_duration_since(Instant::now()))
            .unwrap_or_else(|e| panic!("{e}: {} {:?}", app.status, app.git_status));
    }
}

#[test]
fn branch_switch_conflict_fetch_and_tracking() -> Result<()> {
    let temp = tempfile::tempdir()?;
    let repo = temp.path().join("work");
    let profile = temp.path().join("profile");
    let remote = temp.path().join("remote.git");
    let hooks = temp.path().join("empty-hooks");
    fs::create_dir(&repo)?;
    fs::create_dir(&hooks)?;
    let cli = |args: &[&str]| {
        Command::new("git")
            .current_dir(&repo)
            .args(["-c", "color.ui=false", "-c", "core.quotepath=false"])
            .args(args)
            .output()
            .unwrap()
    };
    let git = |args: &[&str]| {
        let output = cli(args);
        assert!(
            output.status.success(),
            "{args:?}: {}",
            String::from_utf8_lossy(&output.stderr)
        );
        String::from_utf8(output.stdout).unwrap().trim().to_owned()
    };
    git(&["init", "-b", "main"]);
    git(&["config", "core.hooksPath", &path_text(&hooks)]);
    git(&["config", "user.name", "Kestrel Test"]);
    git(&["config", "user.email", "test@example.invalid"]);
    git(&["config", "commit.gpgSign", "false"]);
    let file = repo.join("a.txt");
    fs::write(&file, "one")?;
    git(&["add", "a.txt"]);
    git(&["commit", "-m", "base"]);
    git(&["branch", "功能/demo"]);
    fs::write(&file, "two")?;
    git(&["commit", "-am", "next"]);
    let head = || git(&["rev-parse", "--abbrev-ref", "HEAD"]);
    let instance::Launch::Primary(instance, _) = Instance::start(&profile, None, None, true, None)?
    else {
        bail!("临时配置必须创建独立实例");
    };
    let mut app = Workbench::new(profile, temp.path().join("servers"), instance, None)?;
    let (tx, rx) = mpsc::channel();
    app.initialize(cpui::Waker::new(move || {
        let _ = tx.send(());
    }));
    // 夹具只供 Git 使用，独立桌面联调仍打开实际开发工作区。
    app.service().git.open(app.epoch, &path_text(&repo));
    wait(&mut app, &rx, |w| w.git_status["state"] == "ready");
    let mut ctx = cpui::Context::new(app.palette().native_theme());
    let mut canvas = Offscreen::new(960.0, 650.0, 1.0)?;
    let shortcut = |ctx: &mut cpui::Context, binding: &str| {
        ctx.input
            .shortcuts
            .push(commands::parse_binding(binding).unwrap());
    };
    let button = |ctx: &cpui::Context, name: &str| {
        ctx.accessibility()
            .nodes
            .into_iter()
            .find_map(|(_, node)| {
                (node.role() == Role::Button && node.label() == Some(name)).then_some(node)
            })
            .unwrap_or_else(|| panic!("未显示按钮：{name}"))
    };
    ctx.frame(&mut canvas, &mut app);
    shortcut(&mut ctx, "Ctrl+Alt+G");
    ctx.frame(&mut canvas, &mut app);
    assert!(app.overlay == Overlay::Branches);
    let old = app.branches.generation;
    let generation = app.list_branches().unwrap();
    wait(&mut app, &rx, |w| !w.branches.loading);
    assert_eq!(app.branches.items.len(), 2);
    assert_eq!(app.branches.items[0]["name"], "main");
    let stale = json!({"repoGen":app.epoch,"state":"ready","branches":[{"name":"旧仓库","fullName":"refs/heads/旧仓库"}]});
    app.event(Event::GitBranches(old, stale.clone()));
    assert_eq!(app.branches.items.len(), 2);
    assert!(app.switch_branch(old, "refs/heads/功能/demo").is_none());
    let mut tab = OpenTab::new(app.id(), file.clone(), 0, false);
    tab.recovery_pending = true;
    app.tabs.push(tab);
    assert!(
        app.switch_branch(generation, "refs/heads/功能/demo")
            .is_none()
    );
    assert!(app.branches.error.contains("a.txt"));
    app.tabs.clear();
    // 用真实选择器输入中文并回车，Git CLI 独立核对工作树和状态栏。
    for theme in 0..app.prefs.palettes.len() {
        app.prefs.theme = theme;
        ctx.frame(&mut canvas, &mut app);
        let current = button(&ctx, "当前 · main").bounds().unwrap();
        let status = button(&ctx, "main").bounds().unwrap();
        assert!(
            current.x0 < 32.0 && current.y1 < status.y0,
            "{}",
            app.palette().id
        );
    }
    ctx.input.push_key(Key::Down);
    ctx.frame(&mut canvas, &mut app);
    assert_eq!(app.picker_index, 1);
    ctx.input.push_key(Key::Up);
    ctx.frame(&mut canvas, &mut app);
    assert_eq!(app.picker_index, 0);
    ctx.input.text.push_str("功能");
    ctx.frame(&mut canvas, &mut app);
    // 离屏帧没有 App::update 泵，绘制主题期间到达的引用刷新也需先交付。
    wait(&mut app, &rx, |w| !w.branches.loading);
    assert_eq!(app.branches.visible.len(), 1);
    ctx.input.push_key(Key::Enter);
    ctx.frame(&mut canvas, &mut app);
    assert!(app.git_op.is_some(), "{}", app.branches.error);
    assert!(button(&ctx, "main").is_disabled());
    assert!(app.fetch_branches().is_none());
    assert_eq!(app.status, "Git 操作尚未结束");
    wait(&mut app, &rx, |w| w.git_op.is_none() && !w.git_after_write);
    assert_eq!(head(), "功能/demo", "{}", app.status);
    assert_eq!(app.git_status["branch"], "功能/demo");
    ctx.frame(&mut canvas, &mut app);
    assert!(!button(&ctx, "功能/demo").is_disabled());
    assert_eq!(fs::read_to_string(&file)?, "one");

    fs::write(&file, "conflict")?;
    let conflict = cli(&["switch", "--no-guess", "--", "main"]);
    assert!(!conflict.status.success() && !conflict.stderr.is_empty());
    let generation = app.list_branches().unwrap();
    wait(&mut app, &rx, |w| !w.branches.loading);
    app.switch_branch(generation, "refs/heads/main").unwrap();
    let settled = |w: &Workbench| w.git_op.is_none() && !w.git_after_write && !w.branches.loading;
    wait(&mut app, &rx, settled);
    assert_eq!(app.branches.error.as_bytes(), conflict.stderr);
    assert_eq!(head(), "功能/demo");
    assert_eq!(fs::read_to_string(&file)?, "conflict");
    git(&["restore", "a.txt"]);
    ctx.input.push_key(Key::Escape);
    ctx.frame(&mut canvas, &mut app);
    assert!(app.overlay == Overlay::None);
    shortcut(&mut ctx, "Ctrl+Alt+F");
    ctx.frame(&mut canvas, &mut app);
    assert!(app.overlay == Overlay::Branches && app.git_op.is_some());
    wait(&mut app, &rx, settled);
    assert!(app.branches.error.contains("未配置远程"));
    git(&["clone", "--bare", ".", &path_text(&remote)]);
    git(&[
        "--git-dir",
        &path_text(&remote),
        "branch",
        "feature/new",
        "main",
    ]);
    git(&["remote", "add", "origin", &path_text(&remote)]);
    app.palette_query = "ORIGIN/FEATURE".into();
    app.filter_branches();
    assert!(app.branches.visible.is_empty());
    shortcut(&mut ctx, "Ctrl+Alt+F");
    ctx.frame(&mut canvas, &mut app);
    wait(&mut app, &rx, settled);
    assert_eq!(app.branches.visible.len(), 1, "{}", app.branches.error);
    assert_eq!(head(), "功能/demo");
    assert_eq!(fs::read_to_string(&file)?, "one");
    let remote_ref = "refs/remotes/origin/feature/new";
    assert_eq!(git(&["rev-parse", remote_ref]), git(&["rev-parse", "main"]));
    let generation = app.branches.generation;
    assert!(
        app.switch_branch(generation, "refs/remotes/origin/main")
            .is_none()
    );
    assert!(app.branches.error.contains("未跟踪"));
    app.switch_branch(generation, remote_ref).unwrap();
    wait(&mut app, &rx, settled);
    assert_eq!(head(), "feature/new", "{}", app.status);
    assert_eq!(
        git(&["rev-parse", "--abbrev-ref", "@{upstream}"]),
        "origin/feature/new"
    );
    // 先切回同一提交的本地分支，再由远程行复用已有跟踪分支。
    for (target, expected) in [("refs/heads/main", "main"), (remote_ref, "feature/new")] {
        let generation = app.list_branches().unwrap();
        wait(&mut app, &rx, settled);
        app.switch_branch(generation, target).unwrap();
        wait(&mut app, &rx, settled);
        assert_eq!(head(), expected, "{}", app.status);
        assert_eq!(app.git_status["branch"], expected);
    }
    git(&[
        "--git-dir",
        &path_text(&remote),
        "branch",
        "partial",
        "main",
    ]);
    git(&[
        "remote",
        "add",
        "broken",
        &path_text(&temp.path().join("missing.git")),
    ]);
    app.list_branches().unwrap();
    wait(&mut app, &rx, settled);
    app.fetch_branches().unwrap();
    wait(&mut app, &rx, settled);
    assert!(
        app.branches.error.contains("missing.git"),
        "{}",
        app.branches.error
    );
    assert!(
        app.branches
            .items
            .iter()
            .any(|b| b["name"] == "origin/partial")
    );
    app.switch_workspace(None, None)?;
    app.show_overlay(Overlay::Branches);
    app.branches.generation = app.id();
    app.branches.loading = true;
    app.event(Event::GitBranches(app.branches.generation, stale));
    assert!(app.branches.loading && app.branches.items.is_empty());
    drop(app);
    temp.close()?;
    Ok(())
}
