(function () {
  const KEY = 'deskcast-theme';
  const root = document.documentElement;
  const media = window.matchMedia ? window.matchMedia('(prefers-color-scheme: light)') : null;

  function stored() {
    try { return localStorage.getItem(KEY); } catch (e) { return null; }
  }
  function prefer() {
    return media && media.matches ? 'light' : 'dark';
  }
  function apply(theme) {
    root.setAttribute('data-theme', theme === 'light' ? 'light' : 'dark');
    const btn = document.getElementById('theme-toggle');
    if (!btn) return;
    const light = theme === 'light';
    btn.innerHTML = light
      ? '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" aria-hidden="true"><path d="M21 12.8A9 9 0 1 1 11.2 3a7 7 0 0 0 9.8 9.8z"/></svg><span>暗色</span>'
      : '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" aria-hidden="true"><circle cx="12" cy="12" r="4"/><path d="M12 2v2M12 20v2M4.9 4.9l1.4 1.4M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4"/></svg><span>亮色</span>';
    btn.setAttribute('aria-label', light ? '切换到暗色模式' : '切换到亮色模式');
    btn.title = light ? '当前亮色模式，点击切换到暗色' : '当前暗色模式，点击切换到亮色';
  }
  function toggle() {
    const next = root.getAttribute('data-theme') === 'light' ? 'dark' : 'light';
    try { localStorage.setItem(KEY, next); } catch (e) {}
    apply(next);
  }

  apply(stored() || prefer());

  document.addEventListener('DOMContentLoaded', function () {
    apply(root.getAttribute('data-theme') || stored() || prefer());
    const btn = document.getElementById('theme-toggle');
    if (btn) btn.addEventListener('click', toggle);
  });

  if (media && media.addEventListener) {
    media.addEventListener('change', function () {
      if (!stored()) apply(prefer());
    });
  }
})();
