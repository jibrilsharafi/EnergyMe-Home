// SPDX-License-Identifier: GPL-3.0-or-later

(() => {
    const link = document.querySelector('[data-cloud-terms]');
    const dialog = document.createElement('dialog');
    if (!link || typeof dialog.showModal !== 'function') return;

    dialog.className = 'cloud-terms-dialog';
    dialog.setAttribute('aria-labelledby', 'cloudTermsTitle');
    dialog.innerHTML = `
        <header class="cloud-terms-header">
            <div>
                <span class="cloud-terms-draft">Draft for review</span>
                <h2 id="cloudTermsTitle">EnergyMe Cloud Terms</h2>
            </div>
            <form method="dialog">
                <button type="submit" class="cloud-terms-close" aria-label="Close" autofocus>&times;</button>
            </form>
        </header>
        <div class="cloud-terms-body">
            <p class="cloud-terms-loading"><span role="status">Loading terms…</span> <a data-terms-page>Open terms as a page</a></p>
        </div>
    `;
    document.body.append(dialog);
    const body = dialog.querySelector('.cloud-terms-body');
    const status = body.querySelector('[role="status"]');
    body.querySelector('[data-terms-page]').href = link.href;
    link.setAttribute('aria-haspopup', 'dialog');
    let loading = false;
    let loaded = false;

    link.addEventListener('click', async event => {
        if (event.ctrlKey || event.metaKey || event.shiftKey || event.altKey) return;
        event.preventDefault();
        dialog.showModal();
        if (loaded || loading) return;

        loading = true;
        status.textContent = 'Loading terms…';
        const controller = new AbortController();
        const timeout = setTimeout(() => controller.abort(), 6000);
        try {
            const response = await fetch(link.href, { cache: 'no-cache', signal: controller.signal });
            if (!response.ok) throw new Error('Terms request failed');
            const page = new DOMParser().parseFromString(await response.text(), 'text/html');
            const content = page.querySelector('#cloudTermsContent');
            if (!content) throw new Error('Terms content unavailable');
            body.replaceChildren(...content.children);
            loaded = true;
        } catch (error) {
            status.textContent = 'Could not load the terms here.';
        } finally {
            clearTimeout(timeout);
            loading = false;
        }
    });
})();
