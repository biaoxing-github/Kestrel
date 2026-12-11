//! 把既有后台事件直接唤醒 CPUI；Qt 保留自己的 cxx 入口。
use cpui::Waker;
use kestrel_core::{
    fuzzy::Catalog,
    git::Git,
    hub::{Event, Hub},
    lsp::Lsp,
    search::Searches,
    tasks::Tasks,
    term::Terminals,
    watch::Watches,
};
use std::{path::PathBuf, sync::Arc};

pub(crate) struct Services {
    pub waker: Waker,
    pub events: Arc<Hub<Event>>,
    pub git: Git,
    pub lsp: Lsp,
    pub search: Searches,
    pub index: Catalog,
    pub tasks: Tasks,
    pub terminals: Arc<Terminals>,
    pub watches: Watches,
}

impl Services {
    pub fn new(waker: Waker, servers: PathBuf) -> Self {
        let wake = waker.clone();
        let events = Arc::new(Hub::new(move || wake.wake()));
        let terminals = Arc::new(Terminals::new(events.clone()));
        let lsp = Lsp::new(
            events.clone(),
            servers,
            include_str!("../../core/src/lsp/servers.json").into(),
        );
        Self {
            git: Git::new(events.clone(), lsp.text_sender()),
            lsp,
            search: Searches::new(events.clone()),
            index: Catalog::new(events.clone()),
            tasks: Tasks::new(events.clone(), terminals.clone()),
            watches: Watches::new(events.clone()),
            terminals,
            events,
            waker,
        }
    }
}
