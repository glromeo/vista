console.log('Vista WebView - Loaded from embedded resources');

document.addEventListener('DOMContentLoaded', () => {
    const status = document.getElementById('status');
    status.textContent = '✓ JavaScript loaded and executed successfully';

    console.log('DOM loaded, resources working correctly');
});
