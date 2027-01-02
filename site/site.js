// The page works without this file. It adds the flick, the arrow keys, the sliding tab line and the copy button.
(() => {
  const still = matchMedia('(prefers-reduced-motion: reduce)');

  // The blade opens once its three layers are ready, and again whenever you press the icon.
  const icon = document.querySelector('.icon');
  icon.addEventListener('click', () => icon.classList.toggle('shut'));
  if (!still.matches && !document.hidden) {
    icon.classList.add('shut');
    Promise.allSettled([...icon.children].map(img => img.decode()))
      .then(() => setTimeout(() => icon.classList.remove('shut'), 260));
  }

  // Left and right step through the views from anywhere on the page.
  const views = [...document.querySelectorAll('input[name=view]')];
  const keys = [...document.querySelectorAll('.step button')];
  const step = by => {
    const at = views.findIndex(v => v.checked);
    views[(at + by + views.length) % views.length].click();
  };
  keys[0].parentElement.hidden = false;
  for (const key of keys) key.addEventListener('click', () => step(+key.dataset.step));
  addEventListener('keydown', e => {
    const key = keys[{ ArrowLeft: 0, ArrowRight: 1 }[e.key]];
    if (!key || e.metaKey || e.ctrlKey || e.altKey || e.shiftKey || e.target.closest('input, pre, .desk')) return;
    e.preventDefault();
    key.classList.add('down');
    if (!e.repeat) step(+key.dataset.step);
  });
  addEventListener('keyup', () => keys.forEach(key => key.classList.remove('down')));
  addEventListener('blur', () => keys.forEach(key => key.classList.remove('down')));

  // One line under the tabs, sliding to the chosen one.
  for (const group of document.querySelectorAll('.views')) {
    const place = () => {
      const { offsetLeft: x, offsetTop: y, offsetWidth: w, offsetHeight: h } = group.querySelector(':checked').parentElement;
      group.style.setProperty('--at', `translate(${x}px, ${y + h}px) scaleX(${w})`);
    };
    place();
    group.classList.add('one');
    group.addEventListener('change', () => { group.classList.add('slide'); place(); });
    new ResizeObserver(() => { group.classList.remove('slide'); place(); }).observe(group);
  }

  const copy = document.querySelector('.cmd button');
  if (navigator.clipboard) {
    copy.hidden = false;
    let timer;
    copy.addEventListener('click', async () => {
      try { await navigator.clipboard.writeText(copy.previousElementSibling.textContent); } catch { return; }
      copy.textContent = 'Copied';
      clearTimeout(timer);
      timer = setTimeout(() => { copy.textContent = 'Copy'; }, 1400);
    });
  }
})();