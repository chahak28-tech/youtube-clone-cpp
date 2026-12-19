/* ============================================================================
   YOUTUBE CLONE CLIENT BRIDGE (NovaCPP Wire Protocol)
   Dispatches surgical component updates via /nova/form/* & /nova/action/*
   ============================================================================ */

// Restore theme preference (default: authentic YouTube dark mode)
const savedTheme = localStorage.getItem('yt-theme');
if (savedTheme === 'light' || savedTheme === 'dark') {
    document.documentElement.setAttribute('data-theme', savedTheme);
} else {
    document.documentElement.setAttribute('data-theme', 'dark');
}

document.title = 'YouTube';

window.toggleNovaTheme = () => {
    const current = document.documentElement.getAttribute('data-theme') || 'dark';
    const next = current === 'dark' ? 'light' : 'dark';
    document.documentElement.setAttribute('data-theme', next);
    localStorage.setItem('yt-theme', next);
    window.ytShowToast(next === 'dark' ? 'Dark theme enabled' : 'Light theme enabled');
};

let toastTimer = null;
window.ytShowToast = (msg) => {
    let el = document.getElementById('yt-toast');
    if (!el) {
        el = document.createElement('div');
        el.id = 'yt-toast';
        el.className = 'yt-toast';
        document.body.appendChild(el);
    }
    el.textContent = msg;
    el.classList.add('show');
    if (toastTimer) clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.remove('show'), 2600);
};

async function ytDispatchForm(actionName, payload = {}, scrollTop = false) {
    try {
        const res = await fetch('/nova/form/' + actionName, {
            method: 'POST',
            headers: {
                'Content-Type': 'application/json',
                'X-Nova-Target': 'yt-app'
            },
            body: JSON.stringify(payload),
            credentials: 'same-origin'
        });
        if (!res.ok) {
            window.ytShowToast('Action failed (' + res.status + ')');
            return;
        }
        const html = await res.text();
        const target = document.getElementById('yt-app');
        if (target) {
            if (typeof window.novaMorphInnerHtml === 'function') {
                window.novaMorphInnerHtml(target, html);
            } else {
                target.innerHTML = html;
            }
            if (scrollTop) window.scrollTo({ top: 0, behavior: 'instant' });
            ytSetupInfiniteScroll();
        }
    } catch (err) {
        console.error('[YouTube] Wire error:', err);
        window.ytShowToast('Connection error');
    }
}

async function ytDispatchAction(actionName) {
    try {
        const res = await fetch('/nova/action/' + actionName, {
            method: 'POST',
            headers: { 'X-Nova-Target': 'yt-app' },
            credentials: 'same-origin'
        });
        if (!res.ok) return;
        const html = await res.text();
        const target = document.getElementById('yt-app');
        if (target && typeof window.novaMorphInnerHtml === 'function') {
            window.novaMorphInnerHtml(target, html);
        } else if (target) {
            target.innerHTML = html;
        }
        ytSetupInfiniteScroll();
    } catch (err) {
        console.error('[YouTube] Action error:', err);
    }
}

window.ytGo = (mode) => ytDispatchForm('nav_go', { mode }, true);
window.ytCategory = (categoryId) => ytDispatchForm('select_category', { category_id: categoryId }, true);
window.ytSearch = (q) => ytDispatchForm('search_videos', { q }, true);
window.ytWatch = (videoId) => ytDispatchForm('watch_video', { video_id: videoId }, true);
window.ytToggleSidebar = () => ytDispatchAction('toggle_sidebar');
window.ytToggleDesc = () => ytDispatchAction('toggle_desc');
window.ytToggleLike = (videoId) => ytDispatchForm('toggle_like', { video_id: videoId }, false);
window.ytToggleSave = async (videoId) => {
    await ytDispatchForm('toggle_save', { video_id: videoId }, false);
    window.ytShowToast('Updated Watch later');
};
window.ytQuickSave = async (videoId) => {
    await ytDispatchForm('toggle_save', { video_id: videoId }, false);
    window.ytShowToast('Saved to Watch later');
};
window.ytToggleSub = async (videoId) => {
    await ytDispatchForm('toggle_sub', { video_id: videoId }, false);
};
window.ytShortStep = (delta) => ytDispatchForm('short_step', { delta: String(delta) }, true);

window.ytClearSearch = () => {
    const input = document.getElementById('yt-search-input');
    if (input) {
        input.value = '';
        input.focus();
    }
    const clearBtn = document.querySelector('.yt-search-clear');
    if (clearBtn) clearBtn.style.display = 'none';
};

window.ytShare = async (videoId) => {
    const url = 'https://www.youtube.com/watch?v=' + videoId;
    try {
        await navigator.clipboard.writeText(url);
        window.ytShowToast('Link copied to clipboard');
    } catch {
        window.ytShowToast(url);
    }
};

window.ytVoiceSearch = () => {
    const SpeechRec = window.SpeechRecognition || window.webkitSpeechRecognition;
    if (!SpeechRec) {
        window.ytShowToast('Voice search is not supported in this browser');
        return;
    }
    const rec = new SpeechRec();
    rec.lang = 'en-US';
    window.ytShowToast('Listening...');
    rec.onresult = (event) => {
        const transcript = event.results[0][0].transcript;
        if (transcript) {
            const input = document.getElementById('yt-search-input');
            if (input) input.value = transcript;
            window.ytSearch(transcript);
        }
    };
    rec.onerror = () => window.ytShowToast('Voice search canceled');
    rec.start();
};

// Show/hide clear button on search input typing
document.addEventListener('input', (e) => {
    if (e.target && e.target.id === 'yt-search-input') {
        const btn = document.querySelector('.yt-search-clear');
        if (btn) btn.style.display = e.target.value ? 'flex' : 'none';
    }
});

// Keyboard shortcuts: '/' focuses search (just like YouTube)
document.addEventListener('keydown', (e) => {
    const tag = document.activeElement ? document.activeElement.tagName : '';
    if (tag === 'INPUT' || tag === 'TEXTAREA') return;
    if (e.key === '/') {
        e.preventDefault();
        const input = document.getElementById('yt-search-input');
        if (input) input.focus();
    }
});

// ============================================================================
// INFINITE SCROLL (Appends next YouTube API page without full reload/morph)
// ============================================================================
let ytScrollObserver = null;
let ytLoadingMore = false;

async function ytLoadMoreVideos() {
    if (ytLoadingMore) return;
    const sentinel = document.getElementById('yt-scroll-sentinel');
    if (!sentinel) return;
    const nextToken = sentinel.getAttribute('data-next-token') || '';
    if (!nextToken) {
        sentinel.remove();
        return;
    }

    const mode = sentinel.getAttribute('data-mode') || 'home';
    const cat = sentinel.getAttribute('data-cat') || '0';
    const q = sentinel.getAttribute('data-q') || '';
    const container = mode === 'search'
        ? document.getElementById('yt-search-list')
        : document.getElementById('yt-video-grid');
    if (!container) return;

    ytLoadingMore = true;
    sentinel.classList.add('loading');

    try {
        const params = new URLSearchParams({ mode, cat, q, pageToken: nextToken });
        const res = await fetch('/api/more-videos?' + params.toString(), { credentials: 'same-origin' });
        if (!res.ok) return;
        const data = await res.json();

        if (data && data.html) {
            const tpl = document.createElement('template');
            tpl.innerHTML = data.html;
            const existingIds = new Set(
                Array.from(container.querySelectorAll('[data-video-id]'))
                    .map(el => el.getAttribute('data-video-id'))
            );
            Array.from(tpl.content.children).forEach(card => {
                const vid = card.getAttribute('data-video-id');
                if (!vid || !existingIds.has(vid)) {
                    container.appendChild(card);
                    if (vid) existingIds.add(vid);
                }
            });
        }

        const newToken = (data && data.nextPageToken) ? data.nextPageToken : '';
        if (newToken) {
            sentinel.setAttribute('data-next-token', newToken);
        } else {
            sentinel.remove();
        }
    } catch (err) {
        console.error('[YouTube] Load more error:', err);
    } finally {
        ytLoadingMore = false;
        const s = document.getElementById('yt-scroll-sentinel');
        if (s) s.classList.remove('loading');
    }
}

function ytSetupInfiniteScroll() {
    if (ytScrollObserver) {
        ytScrollObserver.disconnect();
        ytScrollObserver = null;
    }
    const sentinel = document.getElementById('yt-scroll-sentinel');
    if (!sentinel || !('IntersectionObserver' in window)) return;

    ytScrollObserver = new IntersectionObserver((entries) => {
        entries.forEach(entry => {
            if (entry.isIntersecting) {
                ytLoadMoreVideos();
            }
        });
    }, { rootMargin: '400px 0px' });
    ytScrollObserver.observe(sentinel);
}

if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', ytSetupInfiniteScroll);
} else {
    ytSetupInfiniteScroll();
}
