// Apply the saved theme before the first paint. External so the page can use
// a strict Content-Security-Policy without inline scripts.
(function () {
  var theme = 'system';
  try { theme = JSON.parse(localStorage.getItem('auk.playground.v1.settings') || '{}').theme || 'system'; } catch (e) {}
  var dark = theme === 'dark' || (theme === 'system' && matchMedia('(prefers-color-scheme: dark)').matches);
  document.documentElement.dataset.theme = dark ? 'dark' : 'light';
})();
