// Keep the stills in place until the launcher has drawn its first frame.
const shots = document.querySelector('#app .shots')
let started = false, fallback = false, button

async function start(pressed) {
  if (started) return
  started = true
  try {
    const adapter = await navigator.gpu.requestAdapter()
    if (!adapter) throw Error('No WebGPU adapter')
    const { boot } = await import('./live.js?v=6')
    await boot({ adapter, pressed, lost: fallBack })
  } catch (error) {
    fallBack(error)
  } finally {
    button?.remove()
  }
}

// Storage has its own drawing for browsers without WebGPU.
function fallBack(reason) {
  if (fallback) return
  fallback = true
  console.info(`The launcher is showing stills. ${reason?.message ?? reason}`)
  const script = document.createElement('script')
  script.src = new URL('../../storage.js', import.meta.url)
  document.body.append(script)
}

if (!navigator.gpu || typeof WebAssembly !== 'object') fallBack('This browser has no WebGPU.')
else if (navigator.connection?.saveData) {
  // Don't count scrolling past the page as a request to fetch the app.
  button = document.createElement('button')
  button.type = 'button'
  button.className = 'try-launcher'
  button.textContent = 'Try Switchblade'
  button.addEventListener('click', () => {
    button.disabled = true
    button.textContent = 'Opening…'
    start(true)
  }, { once: true })
  shots.append(button)
} else {
  shots.addEventListener('click', () => start(true), { once: true })
  const idle = window.requestIdleCallback ?? (run => setTimeout(run, 200)), begin = () => idle(() => start(false))
  const near = new IntersectionObserver(([entry]) => {
    if (!entry.isIntersecting) return
    near.disconnect()
    if (document.readyState === 'complete') begin()
    else addEventListener('load', begin, { once: true })
  }, { rootMargin: '300px' })
  near.observe(shots)
}
