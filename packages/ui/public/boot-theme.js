(function () {
  try {
    var raw = localStorage.getItem('bf.prefs.theme');
    var pref = raw ? JSON.parse(raw) : 'light';
    var isDark =
      pref === 'dark' ||
      (pref === 'system' &&
        typeof window !== 'undefined' &&
        window.matchMedia &&
        window.matchMedia('(prefers-color-scheme: dark)').matches);
    document.documentElement.setAttribute('data-theme', isDark ? 'dark' : 'light');
  } catch (_err) {
    var fallbackDark =
      typeof window !== 'undefined' &&
      window.matchMedia &&
      window.matchMedia('(prefers-color-scheme: dark)').matches;
    document.documentElement.setAttribute('data-theme', fallbackDark ? 'dark' : 'light');
  }
})();
